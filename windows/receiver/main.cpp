// ScreenShare Receiver v1.0 (Windows 11 x64 — tuned for RTX 5070 + iPhone 17 Pro Max + OBS).
// Features:
//   - Zero-copy D3D11VA hardware decode (HEVC/H.264) with seamless software fallback
//   - Wired USB-C plug-and-play (usbmuxd via Apple Devices/iTunes) + Wi-Fi/LAN + UDP beacon + Bonjour
//   - Low-latency WASAPI audio (Game/App Audio + Mic Audio with volume & mute)
//   - Multi-device mirroring (up to 4 iPhones simultaneously in grid or single focus view)
//   - Crash-safe MKV stream-copy recording (video + audio) & full-res PNG screenshot
//   - OBS Clean Mode (F8: static title, zero overlay, pure video) + floating Stats Overlay (F10)
//   - Optional HMAC-SHA256 Pairing PIN & LAN approval prompt
//   - Live Settings dialog (S / Tab) pushing SetQuality straight to connected iPhones
#include "common.h"
#include "auth.h"
#include "usbmux.h"
#include "audio_out.h"
#include "recorder.h"
#include "decoder.h"
#include "renderer.h"
#include "ss/protocol.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <windns.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifndef DWMWA_USE_IMMUTABLE_DARK_MODE
#define DWMWA_USE_IMMUTABLE_DARK_MODE 20
#endif

using namespace ssr;

static constexpr uint16_t kLanPort = ss::kDefaultTcpPort;
static constexpr uint16_t kBeaconPort = ss::kDefaultUdpBeaconPort;
static constexpr uint16_t kUsbPhonePort = ss::kDefaultUsbPort;
static constexpr size_t kMaxSessions = 4;

static Settings gSet;
static std::mutex gSetM;
static Renderer gR;
static AudioOut gAudio;
static std::atomic<bool> gQuit{false};
static HWND gWnd = nullptr;
static HWND gHudWnd = nullptr;
static HWND gSettingsWnd = nullptr;

static std::atomic<bool> gUsbServiceUp{false};
static std::atomic<int> gUsbDevicesCount{0};
static std::atomic<int> gFocusIdx{-1};  // -1 = auto (grid when >1, single when 1)
static std::atomic<bool> gRecordReq{false};
static std::string gLastNotice;
static uint64_t gNoticeUntilNs = 0;
static std::mutex gNoticeM;

static void setNotice(const std::string& msg, double sec = 3.5) {
  std::lock_guard<std::mutex> lk(gNoticeM);
  gLastNotice = msg;
  gNoticeUntilNs = nowNs() + uint64_t(sec * 1e9);
}

static std::string getActiveNotice() {
  std::lock_guard<std::mutex> lk(gNoticeM);
  if (nowNs() < gNoticeUntilNs) return gLastNotice;
  return {};
}

static std::vector<std::string> getLanIps() {
  std::vector<std::string> out;
  ULONG sz = 16384;
  std::vector<uint8_t> buf(sz);
  auto* addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
  if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                           nullptr, addrs, &sz) == ERROR_BUFFER_OVERFLOW) {
    buf.resize(sz);
    addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
  }
  if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                           nullptr, addrs, &sz) != NO_ERROR) {
    return out;
  }
  for (auto* a = addrs; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp) continue;
    if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
      char b[64]{};
      inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, b, sizeof(b));
      std::string ip = b;
      if (ip.rfind("169.254.", 0) == 0 || ip == "127.0.0.1") continue;
      out.push_back(ip);
    }
  }
  return out;
}

static std::string joinIps(const std::vector<std::string>& ips) {
  std::string s;
  for (size_t i = 0; i < ips.size(); ++i) {
    if (i) s += ", ";
    s += ips[i];
  }
  return s.empty() ? "No LAN IP" : s;
}

// ---------------- per-device session ----------------
struct QueueItem {
  bool isConfig = false;
  ss::VideoConfig cfg;
  uint32_t cfgFlags = 0;
  std::vector<uint8_t> data;
  uint64_t capturePtsNs = 0;
  uint64_t sendNs = 0;
  bool key = false;
};

struct Session {
  int id = 0;
  bool isUsb = false;
  uint32_t usbDeviceId = 0;
  std::string peerName = "iPhone";
  std::string peerAddr;
  SOCKET sock = INVALID_SOCKET;

  std::atomic<bool> alive{true};
  std::atomic<bool> stopReq{false};
  std::atomic<bool> requestKey{false};
  std::atomic<bool> pushQuality{false};
  std::atomic<bool> wantScreenshot{false};
  std::atomic<bool> needKey{true};

  // Video queue & surface
  std::mutex qm;
  std::condition_variable qcv;
  std::deque<QueueItem> q;
  VideoSurface surface;
  MkvRecorder recorder;

  // Audio config cache per source (0=app, 1=mic)
  uint32_t audioRate[2] = {48000, 48000};
  uint8_t audioCh[2] = {2, 2};

  // Stats
  std::atomic<uint64_t> frames{0}, bytes{0}, dropped{0}, decodeNsSum{0}, decodeCount{0};
  std::atomic<int> w{0}, h{0}, codec{2}, streamRot{0}, hw{0}, fps{60};
  std::atomic<double> oneWayMs{-1.0}, rttMs{-1.0};
  std::atomic<uint32_t> phoneEncodeUs{0}, phoneDropped{0};
  std::atomic<int> phoneThermal{0}, phoneBattery{255}, phoneCharging{0};
  std::atomic<bool> recording{false};
  std::atomic<bool> hasAudio{false};

  // Per-connection outgoing sequences & send lock
  std::mutex sendM;
  uint32_t txSeq[256] = {};

  // Threads
  std::thread netT, decT;

  // Snapshot for rate computation
  uint64_t prevFrames = 0, prevBytes = 0, prevT = 0;
  double liveFps = 0.0, liveMbps = 0.0;

  bool sendMsg(ss::Type t, const std::vector<uint8_t>& payload, uint32_t flags = 0) {
    std::lock_guard<std::mutex> lk(sendM);
    if (sock == INVALID_SOCKET) return false;
    auto b = ss::encodeFrame(t, txSeq[uint8_t(t)]++, flags, payload.data(), payload.size());
    size_t o = 0;
    while (o < b.size()) {
      int n = send(sock, reinterpret_cast<const char*>(b.data()) + o, int(b.size() - o), 0);
      if (n <= 0) return false;
      o += size_t(n);
    }
    return true;
  }

  void sendCurrentQuality() {
    ss::SetQuality sq{};
    {
      std::lock_guard<std::mutex> lk(gSetM);
      sq.bitrateKbps = uint32_t(gSet.bitrateMbps) * 1000u;
      sq.maxEdge = uint16_t(gSet.maxEdge);
      sq.fps = uint8_t(gSet.fps);
      sq.codec = uint8_t(gSet.codec);
      sq.flags = 0;
      if (gSet.appAudio) sq.flags |= ss::kQualityAppAudio;
      if (gSet.micAudio) sq.flags |= ss::kQualityMicAudio;
      if (gSet.colorMode == 1) sq.flags |= ss::kQualityFullRange;
    }
    sendMsg(ss::Type::SetQuality, ss::encode(sq));
  }

  void startThreads();
  void stopAndJoin() {
    stopReq = true;
    qcv.notify_all();
    {
      std::lock_guard<std::mutex> lk(sendM);
      if (sock != INVALID_SOCKET) {
        shutdown(sock, SD_BOTH);
        closesocket(sock);
        sock = INVALID_SOCKET;
      }
    }
    if (netT.joinable()) netT.join();
    if (decT.joinable()) decT.join();
    recorder.close();
    recording = false;
    surface.reset();
    alive = false;
  }
};

static std::mutex gSessM;
static std::vector<std::shared_ptr<Session>> gSessions;
static std::atomic<int> gNextSessId{1};
static std::mutex gUsbActiveM;
static std::set<uint32_t> gActiveUsbIds;

static void broadcastQuality() {
  std::lock_guard<std::mutex> lk(gSessM);
  for (auto& s : gSessions) {
    if (s->alive) s->pushQuality = true;
  }
}

static void broadcastKeyframe() {
  std::lock_guard<std::mutex> lk(gSessM);
  for (auto& s : gSessions) {
    if (s->alive) s->requestKey = true;
  }
}

void Session::startThreads() {
  prevT = nowNs();

  decT = std::thread([this] {
    Decoder dec;
    bool open = false;
    int curMatrix = 0;
    bool curFull = false;
    std::vector<uint8_t> lastParamSets;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    while (!gQuit && !stopReq) {
      QueueItem it;
      {
        std::unique_lock<std::mutex> l(qm);
        qcv.wait_for(l, std::chrono::milliseconds(50), [this] { return !q.empty() || gQuit || stopReq; });
        if (q.empty()) continue;
        it = std::move(q.front());
        q.pop_front();
      }
      if (it.isConfig) {
        bool sizeChanged = (it.cfg.width != w.load() || it.cfg.height != h.load());
        w = it.cfg.width;
        h = it.cfg.height;
        codec = int(it.cfg.codec);
        streamRot = it.cfg.rotation;
        fps = it.cfg.fps;
        curFull = (it.cfgFlags & ss::kVideoFlagFullRange) != 0;
        uint32_t matBits = it.cfgFlags & ss::kVideoFlagMatrixMask;
        curMatrix = (matBits == ss::kVideoMatrixBT601) ? 1 : (matBits == ss::kVideoMatrixBT2020) ? 2 : 0;
        lastParamSets = it.cfg.paramSets;

        if (!open || dec.codec != it.cfg.codec || sizeChanged) {
          open = dec.open(it.cfg.codec, it.cfg.width, it.cfg.height, true, gR.dev.Get(), gR.ctx.Get(), &gR.d3dLock);
          hw = (open && dec.hwOn) ? 1 : 0;
          if (!open) setNotice("Decoder open failed!");
          needKey = true;
          requestKey = true;
        }
        continue;
      }
      if (!open) continue;
      if (needKey) {
        if (!it.key) { dropped++; continue; }
        needKey = false;
      }

      // Start/stop crash-safe MKV recording on demand (only for focused/first device to avoid duplicate files)
      bool wantRec = false;
      {
        std::lock_guard<std::mutex> lk(gSessM);
        int fi = gFocusIdx.load();
        if (!gSessions.empty()) {
          int targetId = (fi >= 0 && fi < int(gSessions.size())) ? gSessions[fi]->id : gSessions[0]->id;
          wantRec = gRecordReq.load() && (id == targetId);
        }
      }
      if (wantRec && !recorder.isOpen()) {
        if (recorder.open(dec.codec, w.load(), h.load(), std::max(1, fps.load()), lastParamSets, true)) {
          recording = true;
          setNotice("Recording MKV to Videos\\ScreenShare");
        }
      } else if (!wantRec && recorder.isOpen()) {
        std::string saved = recorder.lastPath();
        recorder.close();
        recording = false;
        setNotice("Saved " + saved);
      }
      if (recorder.isOpen()) {
        recorder.writeVideo(it.data.data(), it.data.size(), it.key, it.capturePtsNs);
      }

      uint64_t t0 = nowNs();
      std::string shotPath;
      bool nk = needKey.load(), rk = requestKey.load();
      if (dec.decode(it.data.data(), it.data.size(), surface, curMatrix, curFull,
                     wantScreenshot, shotPath, nk, rk)) {
        decodeNsSum += nowNs() - t0;
        decodeCount++;
        frames++;
        hw = dec.hwOn ? 1 : 0;
        if (!shotPath.empty()) setNotice("Screenshot saved: " + shotPath);
        if (gWnd) PostMessage(gWnd, WM_APP, 0, 0);
      }
      if (nk) needKey = true;
      if (rk) requestKey = true;
    }
    recorder.close();
    recording = false;
    dec.close();
    CoUninitialize();
  });

  netT = std::thread([this] {
    ss::StreamParser parser;
    std::vector<uint8_t> buf(1 << 16);
    bool haveHello = false;
    bool authed = false;
    bool haveCfg = false;
    std::vector<uint8_t> expectedHmac;
    std::string activePin;
    bool requireApproval = false;
    {
      std::lock_guard<std::mutex> lk(gSetM);
      activePin = gSet.pin;
      requireApproval = gSet.requireApproval;
    }

    int64_t bestRtt = INT64_MAX, offset = 0;
    uint64_t nextPing = 0;
    uint32_t pingCount = 0;
    double ema = -1.0;
    uint64_t lastRx = nowNs();
    bool hasPendingCfg = false;
    QueueItem lastCfgItem;

    while (!gQuit && !stopReq) {
      SOCKET s = sock;
      if (s == INVALID_SOCKET) break;
      fd_set f;
      FD_ZERO(&f);
      FD_SET(s, &f);
      timeval tv{0, 20000};
      int r = select(0, &f, nullptr, nullptr, &tv);
      if (r < 0) break;
      uint64_t t = nowNs();
      if (r > 0) {
        int n = recv(s, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0);
        if (n <= 0) break;
        parser.feed(buf.data(), size_t(n));
        lastRx = t;
      } else if (t - lastRx > 8000000000ull) {
        setNotice(peerName + " timed out");
        break;
      }

      ss::Frame fr;
      bool stop = false;
      for (;;) {
        auto st = parser.next(fr);
        if (st == ss::StreamParser::Status::NeedMore) break;
        if (st == ss::StreamParser::Status::Error) {
          setNotice("Protocol error: " + parser.error());
          stop = true;
          break;
        }
        uint64_t rt = nowNs();
        switch (fr.type) {
          case ss::Type::Hello: {
            auto h = ss::decodeHello(fr.payload);
            if (!h || h->role != 0 || !(h->codecMask & 3) || h->protoMin > 1 || h->protoMax < 1) {
              sendMsg(ss::Type::Bye, ss::encode(ss::Bye{1, "incompatible"}));
              stop = true;
              break;
            }
            peerName = h->name.empty() ? "iPhone" : h->name;
            if ((fr.flags & ss::kHelloFlagUsbTransport) != 0) isUsb = true;

            // Optional LAN Approval prompt (not forced on wired USB-C)
            if (!isUsb && requireApproval) {
              std::wstring prompt = L"Allow iPhone to mirror to this PC?\n\nDevice: " +
                                    utf8ToWide(peerName) + L"\nIP: " + utf8ToWide(peerAddr);
              int ans = MessageBoxW(gWnd, prompt.c_str(), L"ScreenShare Connection Request",
                                    MB_YESNO | MB_ICONQUESTION | MB_TOPMOST);
              if (ans != IDYES) {
                sendMsg(ss::Type::Bye, ss::encode(ss::Bye{2, "rejected by user"}));
                stop = true;
                break;
              }
            }

            haveHello = true;
            // Optional HMAC-SHA256 Pairing PIN challenge (over LAN only when configured)
            if (!isUsb && !activePin.empty()) {
              auto nonce = randomNonce(32);
              expectedHmac = hmacSha256(activePin, nonce);
              ss::Auth chal{ss::AuthStage::Challenge, 1, nonce};
              sendMsg(ss::Type::Auth, ss::encode(chal));
              authed = false;
            } else {
              authed = true;
              ss::HelloAck ack;
              int prefCodec = 2, prefFps = 60, prefBitrate = 25;
              {
                std::lock_guard<std::mutex> lk(gSetM);
                prefCodec = gSet.codec;
                prefFps = gSet.fps;
                prefBitrate = gSet.bitrateMbps;
              }
              if (prefCodec == 2 && (h->codecMask & 2)) ack.codec = ss::Codec::HEVC;
              else if (prefCodec == 1 && (h->codecMask & 1)) ack.codec = ss::Codec::H264;
              else ack.codec = (h->codecMask & 2) ? ss::Codec::HEVC : ss::Codec::H264;
              ack.width = h->maxW;
              ack.height = h->maxH;
              ack.fps = uint8_t(std::min<int>(prefFps, h->maxFps > 0 ? h->maxFps : 60));
              ack.bitrateKbps = uint32_t(prefBitrate) * 1000u;
              codec = int(ack.codec);
              sendMsg(ss::Type::HelloAck, ss::encode(ack));
              sendCurrentQuality();
              setNotice(peerName + " connected (" + (isUsb ? "USB-C" : "Wi-Fi/LAN") + ")");
            }
            break;
          }

          case ss::Type::Auth: {
            if (!haveHello || authed) break;
            auto a = ss::decodeAuth(fr.payload);
            if (!a || a->stage != ss::AuthStage::Response || !constantTimeEqual(a->data, expectedHmac)) {
              ss::Auth res{ss::AuthStage::Result, 0, {}};
              sendMsg(ss::Type::Auth, ss::encode(res));
              sendMsg(ss::Type::Bye, ss::encode(ss::Bye{3, "invalid pairing PIN"}));
              setNotice(peerName + " rejected (bad PIN)");
              stop = true;
              break;
            }
            authed = true;
            sendMsg(ss::Type::Auth, ss::encode(ss::Auth{ss::AuthStage::Result, 1, {}}));
            ss::HelloAck ack;
            {
              std::lock_guard<std::mutex> lk(gSetM);
              ack.codec = (gSet.codec == 1) ? ss::Codec::H264 : ss::Codec::HEVC;
              ack.fps = uint8_t(gSet.fps);
              ack.bitrateKbps = uint32_t(gSet.bitrateMbps) * 1000u;
            }
            sendMsg(ss::Type::HelloAck, ss::encode(ack));
            sendCurrentQuality();
            setNotice(peerName + " paired & connected");
            break;
          }

          case ss::Type::VideoConfig: {
            if (!authed) { stop = true; break; }
            auto c = ss::decodeVideoConfig(fr.payload);
            if (!c) { stop = true; break; }
            haveCfg = true;
            QueueItem it;
            it.isConfig = true;
            it.cfg = *c;
            it.cfgFlags = fr.flags;
            lastCfgItem = it;
            hasPendingCfg = true;
            {
              std::lock_guard<std::mutex> g(qm);
              q.push_back(std::move(it));
            }
            qcv.notify_one();
            break;
          }

          case ss::Type::VideoFrame: {
            if (!authed || !haveCfg) { stop = true; break; }
            auto v = ss::decodeVideoFrame(fr.payload);
            if (!v) { stop = true; break; }
            bytes += v->data.size();
            double ow = double(int64_t(rt) + offset - int64_t(v->sendTimeNs)) / 1e6;
            if (bestRtt != INT64_MAX && ow > -500.0 && ow < 5000.0) {
              ema = (ema < 0.0) ? ow : (ema * 0.9 + ow * 0.1);
              oneWayMs = ema;
            }
            QueueItem it;
            it.data = std::move(v->data);
            it.capturePtsNs = v->capturePtsNs;
            it.sendNs = v->sendTimeNs;
            it.key = v->keyframe;
            {
              std::lock_guard<std::mutex> g(qm);
              if (q.size() > 6) {
                // Preserve any pending VideoConfig so we never wipe config on resync!
                dropped += q.size();
                q.clear();
                if (hasPendingCfg && lastCfgItem.isConfig &&
                    (lastCfgItem.cfg.width != w.load() || lastCfgItem.cfg.height != h.load() ||
                     int(lastCfgItem.cfg.codec) != codec.load())) {
                  q.push_back(lastCfgItem);
                }
                needKey = true;
                requestKey = true;
              }
              q.push_back(std::move(it));
            }
            qcv.notify_one();
            break;
          }

          case ss::Type::AudioConfig: {
            if (!authed) break;
            auto ac = ss::decodeAudioConfig(fr.payload);
            if (!ac) break;
            int idx = (ac->source == ss::AudioSource::Mic) ? 1 : 0;
            audioRate[idx] = ac->sampleRate;
            audioCh[idx] = ac->channels;
            hasAudio = true;
            break;
          }

          case ss::Type::AudioFrame: {
            if (!authed) break;
            auto af = ss::decodeAudioFrame(fr.payload);
            if (!af) break;
            int idx = (af->source == ss::AudioSource::Mic) ? 1 : 0;
            bytes += af->data.size();
            hasAudio = true;
            // Play audio from focused device (or first device in grid mode)
            bool playThis = false;
            {
              std::lock_guard<std::mutex> lk(gSessM);
              int fi = gFocusIdx.load();
              if (!gSessions.empty()) {
                int targetId = (fi >= 0 && fi < int(gSessions.size())) ? gSessions[fi]->id : gSessions[0]->id;
                playThis = (id == targetId);
              }
            }
            if (playThis) {
              gAudio.pushPcmS16(idx, af->data.data(), af->data.size(), audioRate[idx], audioCh[idx]);
            }
            if (recorder.isOpen() && idx == 0) {
              recorder.writeAudio(af->data.data(), af->data.size(), af->capturePtsNs);
            }
            break;
          }

          case ss::Type::Orientation: {
            if (!authed) break;
            auto ori = ss::decodeOrientation(fr.payload);
            if (ori) streamRot = ori->rotation;
            break;
          }

          case ss::Type::Stats: {
            if (!authed) break;
            auto st = ss::decodeStats(fr.payload);
            if (!st) break;
            phoneEncodeUs = st->encodeUs;
            phoneDropped = st->droppedFrames;
            phoneThermal = st->thermalState;
            phoneBattery = st->batteryPct;
            phoneCharging = st->charging;
            break;
          }

          case ss::Type::Pong: {
            auto p = ss::decodePong(fr.payload);
            if (!p) break;
            int64_t rtt = int64_t(rt - p->t1) - int64_t(p->t3 - p->t2);
            if (rtt >= 0 && rtt < bestRtt) {
              bestRtt = rtt;
              offset = ((int64_t(p->t2) - int64_t(p->t1)) + (int64_t(p->t3) - int64_t(rt))) / 2;
              rttMs = double(rtt) / 1e6;
            }
            break;
          }

          case ss::Type::Bye:
            stop = true;
            break;

          default:
            break;
        }
        if (stop) break;
      }
      if (stop) break;

      if (haveCfg && t >= nextPing) {
        sendMsg(ss::Type::Ping, ss::encode(ss::Ping{nowNs()}));
        nextPing = t + 500000000ull;
        if (++pingCount % 20 == 0) bestRtt = INT64_MAX;
      }
      if (requestKey.exchange(false)) sendMsg(ss::Type::RequestKeyframe, {});
      if (pushQuality.exchange(false)) sendCurrentQuality();
    }

    if (isUsb && usbDeviceId > 0) {
      std::lock_guard<std::mutex> lk(gUsbActiveM);
      gActiveUsbIds.erase(usbDeviceId);
    }
    {
      std::lock_guard<std::mutex> lk(sendM);
      if (sock != INVALID_SOCKET) {
        closesocket(sock);
        sock = INVALID_SOCKET;
      }
    }
    stopReq = true;
    qcv.notify_all();
    alive = false;
    setNotice(peerName + " disconnected");
    if (gWnd) PostMessage(gWnd, WM_APP + 1, 0, 0);
  });
}

static void addSession(SOCKET sock, bool isUsb, uint32_t usbDevId, const std::string& addr) {
  std::lock_guard<std::mutex> lk(gSessM);
  // Prune dead sessions first
  for (auto it = gSessions.begin(); it != gSessions.end();) {
    if (!(*it)->alive) {
      (*it)->stopAndJoin();
      it = gSessions.erase(it);
    } else {
      ++it;
    }
  }
  if (gSessions.size() >= kMaxSessions) {
    closesocket(sock);
    return;
  }
  int one = 1;
  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
  int rxBuf = 4 * 1024 * 1024;
  setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rxBuf), sizeof(rxBuf));

  auto s = std::make_shared<Session>();
  s->id = gNextSessId++;
  s->sock = sock;
  s->isUsb = isUsb;
  s->usbDeviceId = usbDevId;
  s->peerAddr = addr;
  s->startThreads();
  gSessions.push_back(std::move(s));
  if (gWnd) PostMessage(gWnd, WM_APP + 1, 0, 0);
}

// ---------------- Bonjour & UDP beacon ----------------
static DNS_SERVICE_REGISTER_REQUEST gDnsReq{};
static DNS_SERVICE_CANCEL gDnsCancel{};
static PDNS_SERVICE_INSTANCE gDnsInst = nullptr;
static bool gDnsActive = false;
static VOID WINAPI dnsCb(DWORD, PVOID, PDNS_SERVICE_INSTANCE) {}

static void startBonjour() {
  char host[256]{};
  gethostname(host, sizeof(host));
  std::wstring wh = utf8ToWide(host);
  std::wstring inst = L"ScreenShare-" + wh + L"._screenshare._tcp.local";
  std::wstring hn = wh + L".local";
  gDnsInst = DnsServiceConstructInstance(inst.c_str(), hn.c_str(), nullptr, nullptr,
                                         kLanPort, 0, 0, 0, nullptr, nullptr);
  if (!gDnsInst) return;
  gDnsReq.Version = DNS_QUERY_REQUEST_VERSION1;
  gDnsReq.InterfaceIndex = 0;
  gDnsReq.pServiceInstance = gDnsInst;
  gDnsReq.pRegisterCompletionCallback = dnsCb;
  if (DnsServiceRegister(&gDnsReq, &gDnsCancel) == DNS_REQUEST_PENDING) gDnsActive = true;
}

static void stopBonjour() {
  if (gDnsActive && gDnsInst) {
    DNS_SERVICE_REGISTER_REQUEST dr{};
    dr.Version = DNS_QUERY_REQUEST_VERSION1;
    dr.pServiceInstance = gDnsInst;
    dr.pRegisterCompletionCallback = dnsCb;
    DnsServiceDeRegister(&dr, nullptr);
    gDnsActive = false;
  }
  if (gDnsInst) {
    DnsServiceFreeInstance(gDnsInst);
    gDnsInst = nullptr;
  }
}

static void beaconThread() {
  SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (u == INVALID_SOCKET) return;
  int bcast = 1;
  setsockopt(u, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(kBeaconPort);
  dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);

  char host[128]{};
  gethostname(host, sizeof(host));
  while (!gQuit) {
    bool lanOn = true, pinOn = false;
    {
      std::lock_guard<std::mutex> lk(gSetM);
      lanOn = gSet.lanEnabled;
      pinOn = !gSet.pin.empty();
    }
    if (lanOn) {
      std::string msg = "SSBEACON1|" + std::to_string(kLanPort) + "|" + host + "|" + (pinOn ? "1" : "0");
      sendto(u, msg.data(), int(msg.size()), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    }
    for (int i = 0; i < 10 && !gQuit; ++i) Sleep(100);
  }
  closesocket(u);
}

static void lanListenerThread() {
  SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
  if (l == INVALID_SOCKET) return;
  int one = 1;
  setsockopt(l, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons(kLanPort);
  if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 4) != 0) {
    setNotice("Cannot listen on TCP port 5005 (already in use?)");
    closesocket(l);
    return;
  }
  startBonjour();
  while (!gQuit) {
    fd_set f;
    FD_ZERO(&f);
    FD_SET(l, &f);
    timeval tv{0, 200000};
    if (select(0, &f, nullptr, nullptr, &tv) <= 0) continue;
    sockaddr_in peer{};
    int plen = sizeof(peer);
    SOCKET c = accept(l, reinterpret_cast<sockaddr*>(&peer), &plen);
    if (c == INVALID_SOCKET) continue;
    bool lanOn = true;
    { std::lock_guard<std::mutex> lk(gSetM); lanOn = gSet.lanEnabled; }
    if (!lanOn) { closesocket(c); continue; }
    char ip[64]{};
    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
    addSession(c, false, 0, ip);
  }
  stopBonjour();
  closesocket(l);
}

static void usbThread() {
  while (!gQuit) {
    bool usbOn = true;
    { std::lock_guard<std::mutex> lk(gSetM); usbOn = gSet.usbEnabled; }
    if (usbOn) {
      std::vector<UsbmuxClient::Device> devs;
      bool svcUp = false;
      UsbmuxClient::listUsbDevices(devs, svcUp);
      gUsbServiceUp = svcUp;
      gUsbDevicesCount = int(devs.size());
      for (const auto& d : devs) {
        {
          std::lock_guard<std::mutex> lk(gUsbActiveM);
          if (gActiveUsbIds.count(d.deviceId)) continue;
        }
        SOCKET s = UsbmuxClient::connectDevicePort(d.deviceId, kUsbPhonePort);
        if (s != INVALID_SOCKET) {
          {
            std::lock_guard<std::mutex> lk(gUsbActiveM);
            gActiveUsbIds.insert(d.deviceId);
          }
          addSession(s, true, d.deviceId, "USB-C #" + std::to_string(d.deviceId));
        }
      }
    }
    for (int i = 0; i < 12 && !gQuit; ++i) Sleep(100);
  }
}

// ---------------- UI helpers ----------------
static bool gFull = false;
static WINDOWPLACEMENT gPrev{sizeof(WINDOWPLACEMENT)};
static bool gDragging = false;
static POINT gDragLast{};
static std::vector<RenderTile> gLastTiles;
static std::string gHudText;
static std::mutex gHudM;

static void applyTopMost(HWND h) {
  bool top = false;
  { std::lock_guard<std::mutex> lk(gSetM); top = gSet.alwaysOnTop; }
  SetWindowPos(h, top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void applyObsCleanMode(HWND h) {
  bool clean = false;
  { std::lock_guard<std::mutex> lk(gSetM); clean = gSet.obsClean; }
  if (clean) {
    SetWindowTextW(h, L"ScreenShare OBS");
    if (gHudWnd) ShowWindow(gHudWnd, SW_HIDE);
  }
  applyTopMost(h);
}

static void toggleFullscreen(HWND h) {
  if (!gFull) {
    GetWindowPlacement(h, &gPrev);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfo(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    SetWindowLong(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                 mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
    gFull = true;
  } else {
    SetWindowLong(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    SetWindowPlacement(h, &gPrev);
    applyTopMost(h);
    SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    gFull = false;
  }
}

static void renderNow() {
  std::vector<std::shared_ptr<Session>> pinned;
  std::vector<RenderTile> tiles;
  {
    std::lock_guard<std::mutex> lk(gSessM);
    int fi = gFocusIdx.load();
    if (fi >= 0 && fi < int(gSessions.size()) && gSessions[fi]->alive) {
      pinned.push_back(gSessions[fi]);
      RenderTile t;
      t.surface = &gSessions[fi]->surface;
      t.streamRot = gSessions[fi]->streamRot.load();
      t.focused = true;
      tiles.push_back(t);
    } else {
      for (auto& s : gSessions) {
        if (!s->alive) continue;
        pinned.push_back(s);
        RenderTile t;
        t.surface = &s->surface;
        t.streamRot = s->streamRot.load();
        tiles.push_back(t);
      }
    }
  }
  gR.draw(tiles);
  gLastTiles = tiles;
}

static void updateHudPos() {
  if (!gHudWnd || !gWnd) return;
  bool show = false;
  {
    std::lock_guard<std::mutex> lk(gSetM);
    show = gSet.showOverlay && !gSet.obsClean;
  }
  if (!show || IsIconic(gWnd)) {
    ShowWindow(gHudWnd, SW_HIDE);
    return;
  }
  POINT pt{12, 12};
  ClientToScreen(gWnd, &pt);
  SetWindowPos(gHudWnd, HWND_TOP, pt.x, pt.y, 460, 48, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  InvalidateRect(gHudWnd, nullptr, TRUE);
}

static void updateStatsAndTitle(HWND h) {
  std::vector<std::shared_ptr<Session>> live;
  {
    std::lock_guard<std::mutex> lk(gSessM);
    for (auto it = gSessions.begin(); it != gSessions.end();) {
      if (!(*it)->alive) {
        (*it)->stopAndJoin();
        it = gSessions.erase(it);
      } else {
        live.push_back(*it);
        ++it;
      }
    }
  }
  uint64_t t = nowNs();
  for (auto& s : live) {
    double dt = double(t - s->prevT) / 1e9;
    if (dt > 0.05) {
      uint64_t fr = s->frames.load(), by = s->bytes.load();
      s->liveFps = double(fr - s->prevFrames) / dt;
      s->liveMbps = double(by - s->prevBytes) * 8.0 / dt / 1e6;
      s->prevFrames = fr;
      s->prevBytes = by;
      s->prevT = t;
    }
  }

  bool clean = false;
  { std::lock_guard<std::mutex> lk(gSetM); clean = gSet.obsClean; }
  std::string notice = getActiveNotice();

  if (live.empty()) {
    auto ips = getLanIps();
    std::string usbStr = gUsbServiceUp ? (gUsbDevicesCount > 0 ? "USB: iPhone detected" : "USB: ready")
                                       : "USB: install Apple Devices app";
    if (!clean) {
      std::string title = "ScreenShare | Waiting — " + joinIps(ips) + ":5005 | " + usbStr;
      if (!notice.empty()) title += " | " + notice;
      SetWindowTextW(h, utf8ToWide(title).c_str());
    }
    std::lock_guard<std::mutex> lk(gHudM);
    gHudText = "Waiting for iPhone   •   Wi-Fi: " + joinIps(ips) + ":5005\n" + usbStr +
               "   •   Right-click or press S for settings";
    updateHudPos();
    return;
  }

  int fi = gFocusIdx.load();
  auto& s = (fi >= 0 && fi < int(live.size())) ? live[fi] : live[0];
  uint64_t dc = s->decodeCount.load();
  double dms = dc ? double(s->decodeNsSum.load()) / double(dc) / 1e6 : 0.0;
  double ow = s->oneWayMs.load();
  int bat = s->phoneBattery.load();
  static const char* kTherm[] = {"OK", "Fair", "Warm", "Hot"};
  const char* th = kTherm[std::clamp(s->phoneThermal.load(), 0, 3)];
  char line1[256]{}, line2[256]{};
  snprintf(line1, sizeof(line1), "%s [%s]  %dx%d %s %s  %.1f fps  %.1f Mbps%s",
           s->peerName.c_str(), s->isUsb ? "USB-C" : "LAN",
           s->w.load(), s->h.load(), s->codec.load() == 1 ? "H.264" : "HEVC",
           s->hw ? "HW" : "SW", s->liveFps, s->liveMbps,
           s->recording ? "  [REC]" : "");
  snprintf(line2, sizeof(line2), "dec %.1fms | net %.1fms | enc %.1fms | drop %llu | bat %s%s | therm %s",
           dms, ow >= 0 ? ow : 0.0, double(s->phoneEncodeUs.load()) / 1000.0,
           (unsigned long long)s->dropped.load(),
           bat <= 100 ? (std::to_string(bat) + "%").c_str() : "?",
           s->phoneCharging ? "+" : "", th);
  {
    std::lock_guard<std::mutex> lk(gHudM);
    gHudText = std::string(line1) + "\n" + (notice.empty() ? std::string(line2) : notice);
  }
  if (!clean) {
    std::string title = std::string("ScreenShare | ") + line1;
    if (live.size() > 1) title += " | " + std::to_string(live.size()) + " devices";
    SetWindowTextW(h, utf8ToWide(title).c_str());
  }
  updateHudPos();
}

// ---------------- Floating Stats HUD ----------------
static LRESULT CALLBACK hudProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_PAINT) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(h, &ps);
    RECT rc{};
    GetClientRect(h, &rc);
    HBRUSH bg = CreateSolidBrush(RGB(18, 18, 24));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(60, 70, 95));
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, 0, 0, rc.right, rc.bottom);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(235, 240, 250));
    HFONT f = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, f);
    std::string txt;
    { std::lock_guard<std::mutex> lk(gHudM); txt = gHudText; }
    RECT tr{10, 6, rc.right - 8, rc.bottom - 4};
    std::wstring wtxt = utf8ToWide(txt);
    DrawTextW(dc, wtxt.c_str(), -1, &tr, DT_LEFT | DT_WORDBREAK);
    SelectObject(dc, of);
    DeleteObject(f);
    EndPaint(h, &ps);
    return 0;
  }
  return DefWindowProc(h, m, w, l);
}

// ---------------- Dark Settings Popup Window ----------------
enum : int {
  IDC_CODEC = 101, IDC_RES, IDC_FPS, IDC_BITRATE, IDC_COLOR,
  IDC_APPAUDIO, IDC_MICAUDIO, IDC_MUTE, IDC_VOL,
  IDC_USB, IDC_LAN, IDC_OBS, IDC_OVERLAY, IDC_TOP, IDC_APPROVAL, IDC_SS_PIN,
  IDC_APPLY, IDC_CLOSE
};
static HWND gCtlCodec, gCtlRes, gCtlFps, gCtlBitrate, gCtlColor;
static HWND gCtlAppA, gCtlMicA, gCtlMute, gCtlVol;
static HWND gCtlUsb, gCtlLan, gCtlObs, gCtlOverlay, gCtlTop, gCtlAppr, gCtlPin;
static HBRUSH gDarkBg = nullptr;

static LRESULT CALLBACK settingsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
      HDC dc = reinterpret_cast<HDC>(w);
      SetTextColor(dc, RGB(230, 235, 245));
      SetBkColor(dc, RGB(32, 34, 44));
      if (!gDarkBg) gDarkBg = CreateSolidBrush(RGB(24, 26, 34));
      return reinterpret_cast<LRESULT>(gDarkBg);
    }
    case WM_ERASEBKGND: {
      HDC dc = reinterpret_cast<HDC>(w);
      RECT rc{}; GetClientRect(h, &rc);
      if (!gDarkBg) gDarkBg = CreateSolidBrush(RGB(24, 26, 34));
      FillRect(dc, &rc, gDarkBg);
      return 1;
    }
    case WM_COMMAND: {
      int id = LOWORD(w);
      if (id == IDC_APPLY) {
        {
          std::lock_guard<std::mutex> lk(gSetM);
          gSet.codec = (SendMessageW(gCtlCodec, CB_GETCURSEL, 0, 0) == 0) ? 2 : 1;
          int resIdx = int(SendMessageW(gCtlRes, CB_GETCURSEL, 0, 0));
          gSet.maxEdge = (resIdx == 1) ? 2560 : (resIdx == 2) ? 1920 : (resIdx == 3) ? 1280 : 0;
          gSet.fps = (SendMessageW(gCtlFps, CB_GETCURSEL, 0, 0) == 1) ? 30 : 60;
          wchar_t b[32]{};
          GetWindowTextW(gCtlBitrate, b, 32);
          gSet.bitrateMbps = std::clamp(_wtoi(b), 5, 80);
          gSet.colorMode = int(SendMessageW(gCtlColor, CB_GETCURSEL, 0, 0));
          gSet.appAudio = SendMessageW(gCtlAppA, BM_GETCHECK, 0, 0) == BST_CHECKED;
          gSet.micAudio = SendMessageW(gCtlMicA, BM_GETCHECK, 0, 0) == BST_CHECKED;
          gSet.mute = SendMessageW(gCtlMute, BM_GETCHECK, 0, 0) == BST_CHECKED;
          GetWindowTextW(gCtlVol, b, 32);
          gSet.volume = std::clamp(_wtoi(b), 0, 100);
          gSet.usbEnabled = SendMessageW(gCtlUsb, BM_GETCHECK, 0, 0) == BST_CHECKED;
          gSet.lanEnabled = SendMessageW(gCtlLan, BM_GETCHECK, 0, 0) == BST_CHECKED;
          gSet.obsClean = SendMessageW(gCtlObs, BM_GETCHECK, 0, 0) == BST_CHECKED;
          gSet.showOverlay = SendMessageW(gCtlOverlay, BM_GETCHECK, 0, 0) == BST_CHECKED;
          gSet.alwaysOnTop = SendMessageW(gCtlTop, BM_GETCHECK, 0, 0) == BST_CHECKED;
          gSet.requireApproval = SendMessageW(gCtlAppr, BM_GETCHECK, 0, 0) == BST_CHECKED;
          wchar_t pb[64]{};
          GetWindowTextW(gCtlPin, pb, 64);
          gSet.pin = wideToUtf8(pb);
          gSet.save();

          gR.colorMode = gSet.colorMode;
          gAudio.appEnabled = gSet.appAudio;
          gAudio.micEnabled = gSet.micAudio;
          gAudio.mute = gSet.mute;
          gAudio.masterGain = float(gSet.volume) / 100.0f;
        }
        applyObsCleanMode(gWnd);
        updateHudPos();
        broadcastQuality();
        setNotice("Settings applied & sent to iPhone");
        renderNow();
      } else if (id == IDC_CLOSE) {
        DestroyWindow(h);
      }
      return 0;
    }
    case WM_DESTROY:
      gSettingsWnd = nullptr;
      return 0;
  }
  return DefWindowProc(h, m, w, l);
}

static void showSettingsWindow() {
  if (gSettingsWnd) { SetForegroundWindow(gSettingsWnd); return; }
  HINSTANCE hi = GetModuleHandleW(nullptr);
  gSettingsWnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"SSSettings", L"ScreenShare Settings",
                                 WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                                 CW_USEDEFAULT, CW_USEDEFAULT, 420, 500, gWnd, nullptr, hi, nullptr);
  BOOL dark = TRUE;
  DwmSetWindowAttribute(gSettingsWnd, DWMWA_USE_IMMUTABLE_DARK_MODE, &dark, sizeof(dark));

  HFONT f = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD st, int x, int y, int w, int hh, int id = 0) {
    HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | st, x, y, w, hh, gSettingsWnd,
                             reinterpret_cast<HMENU>(intptr_t(id)), hi, nullptr);
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    return c;
  };

  Settings s;
  { std::lock_guard<std::mutex> lk(gSetM); s = gSet; }

  int y = 16;
  mk(L"STATIC", L"Codec (iPhone → PC):", 0, 18, y + 3, 170, 22);
  gCtlCodec = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 200, y, 185, 100, IDC_CODEC);
  SendMessageW(gCtlCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"HEVC / H.265 (Best)"));
  SendMessageW(gCtlCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"H.264 (Compat)"));
  SendMessageW(gCtlCodec, CB_SETCURSEL, s.codec == 2 ? 0 : 1, 0); y += 34;

  mk(L"STATIC", L"Max Resolution:", 0, 18, y + 3, 170, 22);
  gCtlRes = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 200, y, 185, 140, IDC_RES);
  for (auto* opt : {L"Native (iPhone 17 PM)", L"2560p (QHD+)", L"1920p (1080p)", L"1280p (720p)"})
    SendMessageW(gCtlRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt));
  int ri = (s.maxEdge == 2560) ? 1 : (s.maxEdge == 1920) ? 2 : (s.maxEdge == 1280) ? 3 : 0;
  SendMessageW(gCtlRes, CB_SETCURSEL, ri, 0); y += 34;

  mk(L"STATIC", L"Target FPS:", 0, 18, y + 3, 170, 22);
  gCtlFps = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 200, y, 185, 100, IDC_FPS);
  SendMessageW(gCtlFps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"60 fps (ReplayKit max)"));
  SendMessageW(gCtlFps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"30 fps"));
  SendMessageW(gCtlFps, CB_SETCURSEL, s.fps <= 30 ? 1 : 0, 0); y += 34;

  mk(L"STATIC", L"Bitrate (5–80 Mbps):", 0, 18, y + 3, 170, 22);
  gCtlBitrate = mk(L"EDIT", std::to_wstring(s.bitrateMbps).c_str(), WS_BORDER | ES_NUMBER, 200, y, 80, 24, IDC_BITRATE); y += 34;

  mk(L"STATIC", L"Color Range:", 0, 18, y + 3, 170, 22);
  gCtlColor = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 200, y, 185, 120, IDC_COLOR);
  for (auto* opt : {L"Auto (from iPhone)", L"Full (0–255)", L"Limited (16–235)"})
    SendMessageW(gCtlColor, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(opt));
  SendMessageW(gCtlColor, CB_SETCURSEL, s.colorMode, 0); y += 36;

  gCtlAppA = mk(L"BUTTON", L"Game / App Audio", BS_AUTOCHECKBOX, 18, y, 175, 22, IDC_APPAUDIO);
  SendMessageW(gCtlAppA, BM_SETCHECK, s.appAudio ? BST_CHECKED : BST_UNCHECKED, 0);
  gCtlMicA = mk(L"BUTTON", L"iPhone Microphone", BS_AUTOCHECKBOX, 200, y, 180, 22, IDC_MICAUDIO);
  SendMessageW(gCtlMicA, BM_SETCHECK, s.micAudio ? BST_CHECKED : BST_UNCHECKED, 0); y += 28;

  gCtlMute = mk(L"BUTTON", L"Mute PC Output", BS_AUTOCHECKBOX, 18, y, 175, 22, IDC_MUTE);
  SendMessageW(gCtlMute, BM_SETCHECK, s.mute ? BST_CHECKED : BST_UNCHECKED, 0);
  mk(L"STATIC", L"Volume %:", 0, 200, y + 2, 80, 22);
  gCtlVol = mk(L"EDIT", std::to_wstring(s.volume).c_str(), WS_BORDER | ES_NUMBER, 285, y, 60, 24, IDC_VOL); y += 34;

  gCtlUsb = mk(L"BUTTON", L"USB-C (usbmuxd)", BS_AUTOCHECKBOX, 18, y, 175, 22, IDC_USB);
  SendMessageW(gCtlUsb, BM_SETCHECK, s.usbEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
  gCtlLan = mk(L"BUTTON", L"Wi-Fi / LAN", BS_AUTOCHECKBOX, 200, y, 175, 22, IDC_LAN);
  SendMessageW(gCtlLan, BM_SETCHECK, s.lanEnabled ? BST_CHECKED : BST_UNCHECKED, 0); y += 28;

  gCtlObs = mk(L"BUTTON", L"OBS Clean Mode (F8)", BS_AUTOCHECKBOX, 18, y, 175, 22, IDC_OBS);
  SendMessageW(gCtlObs, BM_SETCHECK, s.obsClean ? BST_CHECKED : BST_UNCHECKED, 0);
  gCtlOverlay = mk(L"BUTTON", L"Show Stats HUD (F10)", BS_AUTOCHECKBOX, 200, y, 185, 22, IDC_OVERLAY);
  SendMessageW(gCtlOverlay, BM_SETCHECK, s.showOverlay ? BST_CHECKED : BST_UNCHECKED, 0); y += 28;

  gCtlTop = mk(L"BUTTON", L"Always on Top (T)", BS_AUTOCHECKBOX, 18, y, 175, 22, IDC_TOP);
  SendMessageW(gCtlTop, BM_SETCHECK, s.alwaysOnTop ? BST_CHECKED : BST_UNCHECKED, 0);
  gCtlAppr = mk(L"BUTTON", L"Ask Approval (LAN)", BS_AUTOCHECKBOX, 200, y, 185, 22, IDC_APPROVAL);
  SendMessageW(gCtlAppr, BM_SETCHECK, s.requireApproval ? BST_CHECKED : BST_UNCHECKED, 0); y += 34;

  mk(L"STATIC", L"LAN Pairing PIN (opt):", 0, 18, y + 3, 170, 22);
  gCtlPin = mk(L"EDIT", utf8ToWide(s.pin).c_str(), WS_BORDER, 200, y, 185, 24, IDC_SS_PIN); y += 44;

  mk(L"BUTTON", L"Apply & Push to iPhone", BS_DEFPUSHBUTTON, 18, y, 220, 32, IDC_APPLY);
  mk(L"BUTTON", L"Close", 0, 255, y, 130, 32, IDC_CLOSE);
}

// ---------------- Right-Click Context Menu ----------------
enum : UINT {
  IDM_SETTINGS = 2001, IDM_OBS_CLEAN, IDM_OVERLAY, IDM_FULLSCREEN, IDM_TOP,
  IDM_REC, IDM_SHOT, IDM_OPEN_VID, IDM_KEYFRAME, IDM_MUTE, IDM_FLIP,
  IDM_ROT, IDM_SCALE_FIT, IDM_SCALE_STRETCH, IDM_SCALE_CROP, IDM_SCALE_ORIG,
  IDM_GRID, IDM_RESET, IDM_COPY_IP
};

static void showContextMenu(HWND h, int sx, int sy) {
  Settings s;
  { std::lock_guard<std::mutex> lk(gSetM); s = gSet; }
  HMENU menu = CreatePopupMenu();
  AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"Settings... (S)");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (s.obsClean ? MF_CHECKED : 0), IDM_OBS_CLEAN, L"OBS Clean Capture Mode (F8)");
  AppendMenuW(menu, MF_STRING | (s.showOverlay ? MF_CHECKED : 0), IDM_OVERLAY, L"Stats Overlay HUD (F10)");
  AppendMenuW(menu, MF_STRING | (s.alwaysOnTop ? MF_CHECKED : 0), IDM_TOP, L"Always on Top (T)");
  AppendMenuW(menu, MF_STRING | (gFull ? MF_CHECKED : 0), IDM_FULLSCREEN, L"Fullscreen (F11)");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (gRecordReq.load() ? MF_CHECKED : 0), IDM_REC, L"Record MKV Video+Audio (F9)");
  AppendMenuW(menu, MF_STRING, IDM_SHOT, L"Save Screenshot PNG (F12)");
  AppendMenuW(menu, MF_STRING, IDM_OPEN_VID, L"Open Videos Folder");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (s.mute ? MF_CHECKED : 0), IDM_MUTE, L"Mute Audio (A)");
  AppendMenuW(menu, MF_STRING, IDM_KEYFRAME, L"Force Keyframe (K)");
  AppendMenuW(menu, MF_STRING, IDM_ROT, L"Rotate 90° (R)");
  AppendMenuW(menu, MF_STRING | (gR.flipH ? MF_CHECKED : 0), IDM_FLIP, L"Mirror Horizontal (F)");
  AppendMenuW(menu, MF_STRING, IDM_GRID, L"Multi-Device Grid View (G)");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (gR.scaleMode == 0 ? MF_CHECKED : 0), IDM_SCALE_FIT, L"Scale: Fit");
  AppendMenuW(menu, MF_STRING | (gR.scaleMode == 2 ? MF_CHECKED : 0), IDM_SCALE_CROP, L"Scale: Fill / Crop");
  AppendMenuW(menu, MF_STRING | (gR.scaleMode == 1 ? MF_CHECKED : 0), IDM_SCALE_STRETCH, L"Scale: Stretch");
  AppendMenuW(menu, MF_STRING | (gR.scaleMode == 3 ? MF_CHECKED : 0), IDM_SCALE_ORIG, L"Scale: 1:1 Original");
  AppendMenuW(menu, MF_STRING, IDM_RESET, L"Reset View (0)");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, IDM_COPY_IP, L"Copy PC IP Address");

  UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, 0, h, nullptr);
  DestroyMenu(menu);

  switch (cmd) {
    case IDM_SETTINGS: showSettingsWindow(); break;
    case IDM_OBS_CLEAN:
      { std::lock_guard<std::mutex> lk(gSetM); gSet.obsClean = !gSet.obsClean; gSet.save(); }
      applyObsCleanMode(h); updateHudPos(); break;
    case IDM_OVERLAY:
      { std::lock_guard<std::mutex> lk(gSetM); gSet.showOverlay = !gSet.showOverlay; gSet.save(); }
      updateHudPos(); break;
    case IDM_TOP:
      { std::lock_guard<std::mutex> lk(gSetM); gSet.alwaysOnTop = !gSet.alwaysOnTop; gSet.save(); }
      applyTopMost(h); break;
    case IDM_FULLSCREEN: toggleFullscreen(h); break;
    case IDM_REC: gRecordReq = !gRecordReq.load(); break;
    case IDM_SHOT: {
      std::lock_guard<std::mutex> lk(gSessM);
      if (!gSessions.empty()) {
        int fi = gFocusIdx.load();
        int idx = (fi >= 0 && fi < int(gSessions.size())) ? fi : 0;
        gSessions[idx]->wantScreenshot = true;
      }
      break;
    }
    case IDM_OPEN_VID: {
      std::wstring d = knownFolder(FOLDERID_Videos, L"ScreenShare");
      ShellExecuteW(nullptr, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      break;
    }
    case IDM_MUTE:
      { std::lock_guard<std::mutex> lk(gSetM); gSet.mute = !gSet.mute; gAudio.mute = gSet.mute; gSet.save(); }
      setNotice(gAudio.mute ? "Audio muted" : "Audio unmuted"); break;
    case IDM_KEYFRAME: broadcastKeyframe(); setNotice("Keyframe requested"); break;
    case IDM_ROT: gR.userRot = (gR.userRot + 1) & 3; break;
    case IDM_FLIP:
      gR.flipH = !gR.flipH;
      { std::lock_guard<std::mutex> lk(gSetM); gSet.flipH = gR.flipH; gSet.save(); }
      break;
    case IDM_GRID: gFocusIdx = -1; break;
    case IDM_SCALE_FIT: gR.scaleMode = 0; break;
    case IDM_SCALE_STRETCH: gR.scaleMode = 1; break;
    case IDM_SCALE_CROP: gR.scaleMode = 2; break;
    case IDM_SCALE_ORIG: gR.scaleMode = 3; break;
    case IDM_RESET: gR.zoom = 1.0f; gR.panX = gR.panY = 0.0f; gR.userRot = 0; gR.scaleMode = 0; gR.flipH = false; gFocusIdx = -1; break;
    case IDM_COPY_IP: {
      auto ips = getLanIps();
      if (!ips.empty() && OpenClipboard(h)) {
        EmptyClipboard();
        std::string ip = ips[0];
        HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, ip.size() + 1);
        if (hg) {
          memcpy(GlobalLock(hg), ip.c_str(), ip.size() + 1);
          GlobalUnlock(hg);
          SetClipboardData(CF_TEXT, hg);
        }
        CloseClipboard();
        setNotice("Copied IP: " + ip);
      }
      break;
    }
  }
  renderNow();
}

// ---------------- Main Window Proc ----------------
static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_SIZE:
      if (w != SIZE_MINIMIZED) { gR.resize(LOWORD(l), HIWORD(l)); renderNow(); }
      updateHudPos();
      return 0;
    case WM_MOVE:
      updateHudPos();
      return 0;
    case WM_APP:
    case WM_PAINT:
      renderNow();
      ValidateRect(h, nullptr);
      return 0;
    case WM_APP + 1:
      updateStatsAndTitle(h);
      renderNow();
      return 0;
    case WM_TIMER:
      updateStatsAndTitle(h);
      return 0;
    case WM_CONTEXTMENU: {
      POINT pt{short(LOWORD(l)), short(HIWORD(l))};
      if (pt.x == -1 && pt.y == -1) { pt = {40, 40}; ClientToScreen(h, &pt); }
      showContextMenu(h, pt.x, pt.y);
      return 0;
    }
    case WM_LBUTTONDBLCLK:
      toggleFullscreen(h);
      return 0;
    case WM_LBUTTONDOWN: {
      POINT pt{short(LOWORD(l)), short(HIWORD(l))};
      if (gLastTiles.size() > 1 && gFocusIdx.load() < 0) {
        for (size_t i = 0; i < gLastTiles.size(); ++i) {
          if (PtInRect(&gLastTiles[i].rect, pt)) { gFocusIdx = int(i); renderNow(); return 0; }
        }
      }
      gDragging = true;
      gDragLast = pt;
      SetCapture(h);
      return 0;
    }
    case WM_MOUSEMOVE:
      if (gDragging && gR.zoom > 1.0f) {
        POINT pt{short(LOWORD(l)), short(HIWORD(l))};
        gR.panX += float(pt.x - gDragLast.x);
        gR.panY += float(pt.y - gDragLast.y);
        gDragLast = pt;
        renderNow();
      }
      return 0;
    case WM_LBUTTONUP:
      if (gDragging) { gDragging = false; ReleaseCapture(); }
      return 0;
    case WM_MOUSEWHEEL: {
      short d = GET_WHEEL_DELTA_WPARAM(w);
      gR.zoom = std::clamp(gR.zoom * (d > 0 ? 1.12f : 1.0f / 1.12f), 0.25f, 8.0f);
      if (gR.zoom <= 1.0f) { gR.panX = gR.panY = 0.0f; }
      renderNow();
      return 0;
    }
    case WM_KEYDOWN:
      if (w == VK_F11 || w == VK_RETURN) toggleFullscreen(h);
      else if (w == VK_ESCAPE && gFull) toggleFullscreen(h);
      else if (w == 'M') { gR.scaleMode = (gR.scaleMode + 1) & 3; }
      else if (w == 'R') { gR.userRot = (gR.userRot + 1) & 3; }
      else if (w == 'F') { gR.flipH = !gR.flipH; }
      else if (w == '0') { gR.zoom = 1.0f; gR.panX = gR.panY = 0.0f; gR.userRot = 0; gR.scaleMode = 0; gR.flipH = false; gFocusIdx = -1; }
      else if (w == 'G') { gFocusIdx = -1; }
      else if (w >= '1' && w <= '4') { gFocusIdx = int(w - '1'); }
      else if (w == 'T') { std::lock_guard<std::mutex> lk(gSetM); gSet.alwaysOnTop = !gSet.alwaysOnTop; gSet.save(); applyTopMost(h); }
      else if (w == 'A') { std::lock_guard<std::mutex> lk(gSetM); gSet.mute = !gSet.mute; gAudio.mute = gSet.mute; gSet.save(); setNotice(gAudio.mute ? "Audio muted" : "Audio unmuted"); }
      else if (w == 'K') { broadcastKeyframe(); setNotice("Keyframe requested"); }
      else if (w == 'S' || w == VK_TAB) { showSettingsWindow(); return 0; }
      else if (w == VK_F8) { std::lock_guard<std::mutex> lk(gSetM); gSet.obsClean = !gSet.obsClean; gSet.save(); applyObsCleanMode(h); updateHudPos(); }
      else if (w == VK_F9) { gRecordReq = !gRecordReq.load(); }
      else if (w == VK_F10) { std::lock_guard<std::mutex> lk(gSetM); gSet.showOverlay = !gSet.showOverlay; gSet.save(); updateHudPos(); }
      else if (w == VK_F12) {
        std::lock_guard<std::mutex> lk(gSessM);
        if (!gSessions.empty()) {
          int fi = gFocusIdx.load();
          int idx = (fi >= 0 && fi < int(gSessions.size())) ? fi : 0;
          gSessions[idx]->wantScreenshot = true;
        }
      }
      renderNow();
      return 0;
    case WM_DESTROY:
      gQuit = true;
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProc(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE, LPSTR, int) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&icc);

  WSADATA wsa{};
  WSAStartup(MAKEWORD(2, 2), &wsa);

  gSet.load();
  gR.scaleMode = gSet.scaleMode;
  gR.flipH = gSet.flipH;
  gR.colorMode = gSet.colorMode;
  gAudio.appEnabled = gSet.appAudio;
  gAudio.micEnabled = gSet.micAudio;
  gAudio.mute = gSet.mute;
  gAudio.masterGain = float(gSet.volume) / 100.0f;

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = wndProc;
  wc.hInstance = hi;
  wc.lpszClassName = L"SSRecvMain";
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassExW(&wc);

  WNDCLASSEXW hwc{};
  hwc.cbSize = sizeof(hwc);
  hwc.lpfnWndProc = hudProc;
  hwc.hInstance = hi;
  hwc.lpszClassName = L"SSRecvHud";
  hwc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassExW(&hwc);

  WNDCLASSEXW swc{};
  swc.cbSize = sizeof(swc);
  swc.lpfnWndProc = settingsProc;
  swc.hInstance = hi;
  swc.lpszClassName = L"SSSettings";
  swc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassExW(&swc);

  gWnd = CreateWindowExW(0, L"SSRecvMain", L"ScreenShare", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                         CW_USEDEFAULT, CW_USEDEFAULT, 1080, 760, nullptr, nullptr, hi, nullptr);
  BOOL dark = TRUE;
  DwmSetWindowAttribute(gWnd, DWMWA_USE_IMMUTABLE_DARK_MODE, &dark, sizeof(dark));

  if (!gR.init(gWnd, gSet.allowTearing)) {
    MessageBoxW(nullptr, L"Direct3D 11 initialisation failed.", L"ScreenShare", MB_ICONERROR);
    return 1;
  }

  gHudWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                            L"SSRecvHud", L"", WS_POPUP, 0, 0, 460, 48, gWnd, nullptr, hi, nullptr);
  SetLayeredWindowAttributes(gHudWnd, 0, 215, LWA_ALPHA);

  applyObsCleanMode(gWnd);
  updateHudPos();
  gAudio.start();

  SetTimer(gWnd, 1, 500, nullptr);
  std::thread lanT(lanListenerThread), bcnT(beaconThread), usbT(usbThread);

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  gQuit = true;
  {
    std::lock_guard<std::mutex> lk(gSessM);
    for (auto& s : gSessions) s->stopAndJoin();
    gSessions.clear();
  }
  if (lanT.joinable()) lanT.join();
  if (bcnT.joinable()) bcnT.join();
  if (usbT.joinable()) usbT.join();
  gAudio.stop();
  gR.shutdown();
  if (gDarkBg) DeleteObject(gDarkBg);
  WSACleanup();
  CoUninitialize();
  return 0;
}
