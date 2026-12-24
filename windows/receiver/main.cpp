// ScreenShare Pro v2.0 — Windows 11 x64 Receiver
// Optimized for iPhone 17 Pro Max + RTX 5070 + Ryzen 9 9900X3D + OBS Studio.
//
// 3 Switchable Engines:
//   0 = ScreenShare Pro App (ReplayKit + USB-C usbmuxd + Wi-Fi, zero driver conflicts)
//   1 = AirPlay 2 Receiver (UxPlay 4K HEVC sidecar — zero IPA needed!)
//   2 = QuickTime USB Wired (no-app guide/launcher — bypasses ReplayKit 50MB & 1920px cap)
//
// 3+ Switchable OBS Outputs:
//   - OBS Window Capture (WGC-safe Flip no tearing default, OR BitBlt-Safe GDI for ALL capture modes!)
//   - Spout2 Zero-Copy GPU Texture Sender ("ScreenShare Pro" — 0% CPU, <0.05 ms!)
//   - DirectShow Virtual Camera ("ScreenShare Virtual Camera" — Video Capture Device, Discord, Zoom!)
//   - Local HTTP MJPEG Server (http://127.0.0.1:5008/stream — OBS Browser/Media Source!)
#include "common.h"
#include "auth.h"
#include "usbmux.h"
#include "audio_out.h"
#include "recorder.h"
#include "decoder.h"
#include "renderer.h"
#include "sidecar.h"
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
#include <sstream>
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
static constexpr uint16_t kPrefsPort = ss::kDefaultPrefsPort;
static constexpr size_t kMaxSessions = 4;

static Settings gSet;
static std::mutex gSetM;
static Renderer gR;
static AudioOut gAudio;
static SidecarManager gSidecar;
static std::atomic<bool> gQuit{false};
static HWND gWnd = nullptr;
static HWND gHudWnd = nullptr;
static HWND gSettingsWnd = nullptr;

static std::atomic<bool> gUsbServiceUp{false};
static std::atomic<int> gUsbDevicesCount{0};
static std::atomic<int> gFocusIdx{-1};
static std::atomic<bool> gRecordReq{false};
static std::atomic<uint64_t> gRenderFrames{0};
static std::string gLastNotice;
static uint64_t gNoticeUntilNs = 0;
static std::mutex gNoticeM;

static void setNotice(const std::string& msg, double sec = 4.0) {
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
                           nullptr, addrs, &sz) != NO_ERROR) return out;
  for (auto* a = addrs; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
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
  for (size_t i = 0; i < ips.size(); ++i) { if (i) s += ", "; s += ips[i]; }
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

  std::mutex qm;
  std::condition_variable qcv;
  std::deque<QueueItem> q;
  VideoSurface surface;
  MkvRecorder recorder;

  uint32_t audioRate[2] = {48000, 48000};
  uint8_t audioCh[2] = {2, 2};

  std::atomic<uint64_t> frames{0}, rxFrames{0}, bytes{0}, dropped{0}, decodeNsSum{0}, decodeCount{0};
  std::atomic<int> w{0}, h{0}, codec{2}, streamRot{0}, rawOri{0}, hw{0}, fps{60};
  std::atomic<double> oneWayMs{-1.0}, rttMs{-1.0};
  std::atomic<uint32_t> phoneEncodeUs{0}, phoneDropped{0};
  std::atomic<int> phoneThermal{0}, phoneBattery{255}, phoneCharging{0};
  std::atomic<bool> recording{false};
  std::atomic<bool> hasAudio{false};

  std::mutex sendM;
  uint32_t txSeq[256] = {};
  std::thread netT, decT;

  uint64_t prevFrames = 0, prevRxFrames = 0, prevBytes = 0, prevT = 0;
  double liveFps = 0.0, liveRxFps = 0.0, liveMbps = 0.0;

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
      if (gSet.latencyMode == 0) sq.flags |= ss::kQualityLowLatency;
      else if (gSet.latencyMode == 1) sq.flags |= ss::kQualityBalanced;
      else sq.flags |= ss::kQualitySmooth;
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

static void applyLiveSettingsToSubsystems() {
  Settings s;
  { std::lock_guard<std::mutex> lk(gSetM); s = gSet; }
  gR.colorMode = s.colorMode;
  gR.sharpen = s.sharpen;
  gR.rotMode = s.rotMode;
  gR.flipH = s.flipH;
  gR.scaleMode = s.scaleMode;
  gR.bgMode = s.bgMode;
  gR.bezelFrame = s.bezelFrame;
  gR.obsCompatMode = s.obsCompatMode;
  gR.spout.enabled = s.spoutEnabled;
  gR.vcam.enabled = s.vcamEnabled;
  if (!s.vcamEnabled) gR.vcam.close();
  if (s.mjpegEnabled && !gR.mjpeg.running) gR.mjpeg.start();
  else if (!s.mjpegEnabled && gR.mjpeg.running) gR.mjpeg.stop();

  gAudio.appEnabled = s.appAudio;
  gAudio.micEnabled = s.micAudio;
  gAudio.mute = s.mute;
  gAudio.appGain = float(s.appVol) / 100.0f;
  gAudio.micGain = float(s.micVol) / 100.0f;
  gAudio.delayMs = s.audioDelayMs;
}

static void broadcastQuality() {
  std::lock_guard<std::mutex> lk(gSessM);
  for (auto& s : gSessions) { if (s->alive) s->pushQuality = true; }
}
static void broadcastKeyframe() {
  std::lock_guard<std::mutex> lk(gSessM);
  for (auto& s : gSessions) { if (s->alive) s->requestKey = true; }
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
        qcv.wait_for(l, std::chrono::milliseconds(30), [this] { return !q.empty() || gQuit || stopReq; });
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
        rawOri = int((it.cfgFlags & ss::kVideoRawOriMask) >> ss::kVideoRawOriShift);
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
    bool haveHello = false, authed = false, haveCfg = false;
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
      fd_set f; FD_ZERO(&f); FD_SET(s, &f);
      timeval tv{0, 10000};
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
        if (st == ss::StreamParser::Status::Error) { setNotice("Protocol error: " + parser.error()); stop = true; break; }
        uint64_t rt = nowNs();
        switch (fr.type) {
          case ss::Type::Hello: {
            auto h = ss::decodeHello(fr.payload);
            if (!h || h->role != 0 || !(h->codecMask & 3) || h->protoMin > 1 || h->protoMax < 1) {
              sendMsg(ss::Type::Bye, ss::encode(ss::Bye{1, "incompatible"}));
              stop = true; break;
            }
            peerName = h->name.empty() ? "iPhone" : h->name;
            if ((fr.flags & ss::kHelloFlagUsbTransport) != 0) isUsb = true;

            if (!isUsb && requireApproval) {
              std::wstring prompt = L"Allow iPhone to mirror to this PC?\n\nDevice: " +
                                    utf8ToWide(peerName) + L"\nIP: " + utf8ToWide(peerAddr);
              if (MessageBoxW(gWnd, prompt.c_str(), L"ScreenShare Connection Request",
                              MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES) {
                sendMsg(ss::Type::Bye, ss::encode(ss::Bye{2, "rejected"}));
                stop = true; break;
              }
            }
            haveHello = true;
            if (!isUsb && !activePin.empty()) {
              auto nonce = randomNonce(32);
              expectedHmac = hmacSha256(activePin, nonce);
              sendMsg(ss::Type::Auth, ss::encode(ss::Auth{ss::AuthStage::Challenge, 1, nonce}));
              authed = false;
            } else {
              authed = true;
              ss::HelloAck ack;
              int prefCodec = 2, prefFps = 60, prefBr = 35;
              { std::lock_guard<std::mutex> lk(gSetM); prefCodec = gSet.codec; prefFps = gSet.fps; prefBr = gSet.bitrateMbps; }
              ack.codec = (prefCodec == 1 && (h->codecMask & 1)) ? ss::Codec::H264 : ss::Codec::HEVC;
              ack.width = h->maxW; ack.height = h->maxH;
              ack.fps = uint8_t(prefFps);
              ack.bitrateKbps = uint32_t(prefBr) * 1000u;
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
              sendMsg(ss::Type::Auth, ss::encode(ss::Auth{ss::AuthStage::Result, 0, {}}));
              sendMsg(ss::Type::Bye, ss::encode(ss::Bye{3, "invalid PIN"}));
              stop = true; break;
            }
            authed = true;
            sendMsg(ss::Type::Auth, ss::encode(ss::Auth{ss::AuthStage::Result, 1, {}}));
            ss::HelloAck ack;
            { std::lock_guard<std::mutex> lk(gSetM); ack.codec = (gSet.codec == 1) ? ss::Codec::H264 : ss::Codec::HEVC; ack.fps = uint8_t(gSet.fps); ack.bitrateKbps = uint32_t(gSet.bitrateMbps) * 1000u; }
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
            QueueItem it; it.isConfig = true; it.cfg = *c; it.cfgFlags = fr.flags;
            lastCfgItem = it; hasPendingCfg = true;
            { std::lock_guard<std::mutex> g(qm); q.push_back(std::move(it)); }
            qcv.notify_one();
            break;
          }
          case ss::Type::VideoFrame: {
            if (!authed || !haveCfg) { stop = true; break; }
            auto v = ss::decodeVideoFrame(fr.payload);
            if (!v) { stop = true; break; }
            rxFrames++;
            bytes += v->data.size();
            double ow = double(int64_t(rt) + offset - int64_t(v->sendTimeNs)) / 1e6;
            if (bestRtt != INT64_MAX && ow > -500.0 && ow < 5000.0) {
              ema = (ema < 0.0) ? ow : (ema * 0.9 + ow * 0.1);
              oneWayMs = ema;
            }
            size_t maxQ = 6;
            {
              std::lock_guard<std::mutex> lk(gSetM);
              maxQ = (gSet.latencyMode == 0) ? 2 : (gSet.latencyMode == 2) ? 12 : 6;
            }
            QueueItem it;
            it.data = std::move(v->data); it.capturePtsNs = v->capturePtsNs; it.sendNs = v->sendTimeNs; it.key = v->keyframe;
            {
              std::lock_guard<std::mutex> g(qm);
              if (q.size() > maxQ) {
                dropped += q.size();
                q.clear();
                if (hasPendingCfg && lastCfgItem.isConfig &&
                    (lastCfgItem.cfg.width != w.load() || lastCfgItem.cfg.height != h.load() || int(lastCfgItem.cfg.codec) != codec.load())) {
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
            audioRate[idx] = ac->sampleRate; audioCh[idx] = ac->channels; hasAudio = true;
            break;
          }
          case ss::Type::AudioFrame: {
            if (!authed) break;
            auto af = ss::decodeAudioFrame(fr.payload);
            if (!af) break;
            int idx = (af->source == ss::AudioSource::Mic) ? 1 : 0;
            bytes += af->data.size(); hasAudio = true;
            bool playThis = false;
            {
              std::lock_guard<std::mutex> lk(gSessM);
              int fi = gFocusIdx.load();
              if (!gSessions.empty()) {
                int targetId = (fi >= 0 && fi < int(gSessions.size())) ? gSessions[fi]->id : gSessions[0]->id;
                playThis = (id == targetId);
              }
            }
            if (playThis) gAudio.pushPcmS16(idx, af->data.data(), af->data.size(), audioRate[idx], audioCh[idx]);
            if (recorder.isOpen() && idx == 0) recorder.writeAudio(af->data.data(), af->data.size(), af->capturePtsNs);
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
            phoneEncodeUs = st->encodeUs; phoneDropped = st->droppedFrames;
            phoneThermal = st->thermalState; phoneBattery = st->batteryPct; phoneCharging = st->charging;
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
          case ss::Type::Bye: stop = true; break;
          default: break;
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
      if (sock != INVALID_SOCKET) { closesocket(sock); sock = INVALID_SOCKET; }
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
  for (auto it = gSessions.begin(); it != gSessions.end();) {
    if (!(*it)->alive) { (*it)->stopAndJoin(); it = gSessions.erase(it); }
    else ++it;
  }
  if (gSessions.size() >= kMaxSessions) { closesocket(sock); return; }
  int one = 1;
  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
  int rxBuf = 4 * 1024 * 1024;
  setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rxBuf), sizeof(rxBuf));

  auto s = std::make_shared<Session>();
  s->id = gNextSessId++; s->sock = sock; s->isUsb = isUsb; s->usbDeviceId = usbDevId; s->peerAddr = addr;
  s->startThreads();
  gSessions.push_back(std::move(s));
  if (gWnd) PostMessage(gWnd, WM_APP + 1, 0, 0);
}

// ---------------- TCP 5009 Live Prefs Sync from iOS .ipa (zero App Groups!) ----------------
static void prefsSyncThread() {
  SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
  if (l == INVALID_SOCKET) return;
  int one = 1;
  setsockopt(l, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons(kPrefsPort);
  if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 4) != 0) { closesocket(l); return; }

  while (!gQuit) {
    fd_set f; FD_ZERO(&f); FD_SET(l, &f);
    timeval tv{0, 200000};
    if (select(0, &f, nullptr, nullptr, &tv) <= 0) continue;
    SOCKET c = accept(l, nullptr, nullptr);
    if (c == INVALID_SOCKET) continue;
    char buf[2048]{};
    int n = recv(c, buf, sizeof(buf) - 1, 0);
    closesocket(c);
    if (n <= 0) continue;

    std::istringstream iss(std::string(buf, size_t(n)));
    std::string line;
    bool changed = false;
    {
      std::lock_guard<std::mutex> lk(gSetM);
      while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        int iv = atoi(v.c_str());
        if (k == "codec") { gSet.codec = std::clamp(iv, 1, 2); changed = true; }
        else if (k == "maxEdge") { gSet.maxEdge = std::max(0, iv); changed = true; }
        else if (k == "fps") { gSet.fps = std::clamp(iv, 15, 120); changed = true; }
        else if (k == "latency") { gSet.latencyMode = std::clamp(iv, 0, 2); changed = true; }
        else if (k == "bitrate") { gSet.bitrateMbps = std::clamp(iv, 5, 100); changed = true; }
        else if (k == "color") { gSet.colorMode = std::clamp(iv, 0, 2); changed = true; }
        else if (k == "rotMode") { gSet.rotMode = std::clamp(iv, 0, 5); changed = true; }
        else if (k == "appAudio") { gSet.appAudio = (iv != 0); changed = true; }
        else if (k == "micAudio") { gSet.micAudio = (iv != 0); changed = true; }
      }
      if (changed) gSet.save();
    }
    if (changed) {
      applyLiveSettingsToSubsystems();
      broadcastQuality();
      setNotice("Synced toggles from iPhone app");
      if (gWnd) PostMessage(gWnd, WM_APP, 0, 0);
    }
  }
  closesocket(l);
}

// ---------------- Bonjour, UDP Beacon, LAN & USB ----------------
static DNS_SERVICE_REGISTER_REQUEST gDnsReq{};
static DNS_SERVICE_CANCEL gDnsCancel{};
static PDNS_SERVICE_INSTANCE gDnsInst = nullptr;
static bool gDnsActive = false;
static VOID WINAPI dnsCb(DWORD, PVOID, PDNS_SERVICE_INSTANCE) {}

static void startBonjour() {
  char host[256]{}; gethostname(host, sizeof(host));
  std::wstring wh = utf8ToWide(host);
  std::wstring inst = L"ScreenShare-" + wh + L"._screenshare._tcp.local";
  std::wstring hn = wh + L".local";
  gDnsInst = DnsServiceConstructInstance(inst.c_str(), hn.c_str(), nullptr, nullptr, kLanPort, 0, 0, 0, nullptr, nullptr);
  if (!gDnsInst) return;
  gDnsReq.Version = DNS_QUERY_REQUEST_VERSION1; gDnsReq.InterfaceIndex = 0;
  gDnsReq.pServiceInstance = gDnsInst; gDnsReq.pRegisterCompletionCallback = dnsCb;
  if (DnsServiceRegister(&gDnsReq, &gDnsCancel) == DNS_REQUEST_PENDING) gDnsActive = true;
}

static void stopBonjour() {
  if (gDnsActive && gDnsInst) {
    DNS_SERVICE_REGISTER_REQUEST dr{}; dr.Version = DNS_QUERY_REQUEST_VERSION1;
    dr.pServiceInstance = gDnsInst; dr.pRegisterCompletionCallback = dnsCb;
    DnsServiceDeRegister(&dr, nullptr); gDnsActive = false;
  }
  if (gDnsInst) { DnsServiceFreeInstance(gDnsInst); gDnsInst = nullptr; }
}

static void beaconThread() {
  SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (u == INVALID_SOCKET) return;
  int bcast = 1; setsockopt(u, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
  sockaddr_in dst{}; dst.sin_family = AF_INET; dst.sin_port = htons(kBeaconPort); dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
  char host[128]{}; gethostname(host, sizeof(host));
  while (!gQuit) {
    bool lanOn = true, pinOn = false;
    { std::lock_guard<std::mutex> lk(gSetM); lanOn = gSet.lanEnabled; pinOn = !gSet.pin.empty(); }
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
  int one = 1; setsockopt(l, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons(kLanPort);
  if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 4) != 0) {
    setNotice("Cannot listen on TCP port 5005"); closesocket(l); return;
  }
  startBonjour();
  while (!gQuit) {
    fd_set f; FD_ZERO(&f); FD_SET(l, &f); timeval tv{0, 200000};
    if (select(0, &f, nullptr, nullptr, &tv) <= 0) continue;
    sockaddr_in peer{}; int plen = sizeof(peer);
    SOCKET c = accept(l, reinterpret_cast<sockaddr*>(&peer), &plen);
    if (c == INVALID_SOCKET) continue;
    bool lanOn = true;
    { std::lock_guard<std::mutex> lk(gSetM); lanOn = gSet.lanEnabled; }
    if (!lanOn) { closesocket(c); continue; }
    char ip[64]{}; inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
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
        { std::lock_guard<std::mutex> lk(gUsbActiveM); if (gActiveUsbIds.count(d.deviceId)) continue; }
        SOCKET s = UsbmuxClient::connectDevicePort(d.deviceId, kUsbPhonePort);
        if (s != INVALID_SOCKET) {
          { std::lock_guard<std::mutex> lk(gUsbActiveM); gActiveUsbIds.insert(d.deviceId); }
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
  bool top = false; { std::lock_guard<std::mutex> lk(gSetM); top = gSet.alwaysOnTop; }
  SetWindowPos(h, top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void applyObsCleanMode(HWND h) {
  bool clean = false; { std::lock_guard<std::mutex> lk(gSetM); clean = gSet.obsClean; }
  if (clean) {
    SetWindowTextW(h, L"ScreenShare OBS");
    if (gHudWnd) ShowWindow(gHudWnd, SW_HIDE);
  }
  applyTopMost(h);
}

static void toggleFullscreen(HWND h) {
  if (!gFull) {
    GetWindowPlacement(h, &gPrev);
    MONITORINFO mi{sizeof(mi)}; GetMonitorInfo(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    SetWindowLong(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                 mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
    gFull = true;
  } else {
    SetWindowLong(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    SetWindowPlacement(h, &gPrev); applyTopMost(h);
    SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    gFull = false;
  }
}

static void renderNow() {
  std::vector<std::shared_ptr<Session>> pinned;
  std::vector<RenderTile> tiles;
  int fpsHint = 60;
  {
    std::lock_guard<std::mutex> lk(gSessM);
    int fi = gFocusIdx.load();
    if (fi >= 0 && fi < int(gSessions.size()) && gSessions[fi]->alive) {
      pinned.push_back(gSessions[fi]);
      RenderTile t; t.surface = &gSessions[fi]->surface; t.streamRot = gSessions[fi]->streamRot.load(); t.focused = true;
      fpsHint = gSessions[fi]->fps.load();
      tiles.push_back(t);
    } else {
      for (auto& s : gSessions) {
        if (!s->alive) continue;
        pinned.push_back(s);
        RenderTile t; t.surface = &s->surface; t.streamRot = s->streamRot.load();
        fpsHint = s->fps.load();
        tiles.push_back(t);
      }
    }
  }
  gR.draw(tiles, fpsHint);
  gRenderFrames++;
  gLastTiles = tiles;
}

static void updateHudPos() {
  if (!gHudWnd || !gWnd) return;
  bool show = false;
  { std::lock_guard<std::mutex> lk(gSetM); show = gSet.showOverlay && !gSet.obsClean; }
  if (!show || IsIconic(gWnd)) { ShowWindow(gHudWnd, SW_HIDE); return; }
  POINT pt{12, 12}; ClientToScreen(gWnd, &pt);
  SetWindowPos(gHudWnd, HWND_TOP, pt.x, pt.y, 560, 52, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  InvalidateRect(gHudWnd, nullptr, TRUE);
}

static void updateStatsAndTitle(HWND h) {
  std::vector<std::shared_ptr<Session>> live;
  {
    std::lock_guard<std::mutex> lk(gSessM);
    for (auto it = gSessions.begin(); it != gSessions.end();) {
      if (!(*it)->alive) { (*it)->stopAndJoin(); it = gSessions.erase(it); }
      else { live.push_back(*it); ++it; }
    }
  }
  uint64_t t = nowNs();
  for (auto& s : live) {
    double dt = double(t - s->prevT) / 1e9;
    if (dt > 0.05) {
      uint64_t fr = s->frames.load(), rf = s->rxFrames.load(), by = s->bytes.load();
      s->liveFps = double(fr - s->prevFrames) / dt;
      s->liveRxFps = double(rf - s->prevRxFrames) / dt;
      s->liveMbps = double(by - s->prevBytes) * 8.0 / dt / 1e6;
      s->prevFrames = fr; s->prevRxFrames = rf; s->prevBytes = by; s->prevT = t;
    }
  }

  Settings set; { std::lock_guard<std::mutex> lk(gSetM); set = gSet; }
  std::string notice = getActiveNotice();
  std::string outBadges;
  if (gR.spout.available() && set.spoutEnabled) outBadges += " [SPOUT2]";
  if (set.vcamEnabled) outBadges += " [VCAM]";
  if (set.mjpegEnabled) outBadges += " [:5008]";
  if (gSidecar.isUxPlayRunning()) outBadges += " [AIRPLAY2]";

  if (live.empty()) {
    auto ips = getLanIps();
    std::string usbStr = gUsbServiceUp ? (gUsbDevicesCount > 0 ? "USB: iPhone detected" : "USB: ready")
                                       : "USB: install Apple Devices";
    if (!set.obsClean) {
      std::string title = "ScreenShare Pro v2.0 | " + joinIps(ips) + ":5005 | " + usbStr + outBadges;
      if (!notice.empty()) title += " | " + notice;
      SetWindowTextW(h, utf8ToWide(title).c_str());
    }
    std::lock_guard<std::mutex> lk(gHudM);
    gHudText = "Waiting for iPhone   •   Wi-Fi: " + joinIps(ips) + ":5005   •   " + usbStr + outBadges +
               "\nRight-click or press S for Engines, OBS (Spout2/VCam/BitBlt), Rotation, Latency & FPS";
    updateHudPos();
    return;
  }

  int fi = gFocusIdx.load();
  auto& s = (fi >= 0 && fi < int(live.size())) ? live[fi] : live[0];
  uint64_t dc = s->decodeCount.load();
  double dms = dc ? double(s->decodeNsSum.load()) / double(dc) / 1e6 : 0.0;
  double ow = s->oneWayMs.load();
  int bat = s->phoneBattery.load();
  int appliedDeg = resolveRotation(s->streamRot.load(), set.rotMode) * 90;
  static const char* kTherm[] = {"OK", "Fair", "Warm", "Hot"};
  const char* th = kTherm[std::clamp(s->phoneThermal.load(), 0, 3)];

  char l1[256]{}, l2[256]{};
  snprintf(l1, sizeof(l1), "%s [%s]  in %dx%d -> win %dx%d  %s %s  %.1f/%.1f fps  %.1f Mbps%s%s",
           s->peerName.c_str(), s->isUsb ? "USB-C" : "LAN",
           s->w.load(), s->h.load(), gR.bw, gR.bh,
           s->codec.load() == 1 ? "H.264" : "HEVC", s->hw ? "HW" : "SW",
           s->liveRxFps, s->liveFps, s->liveMbps,
           s->recording ? " [REC]" : "", outBadges.c_str());
  snprintf(l2, sizeof(l2), "ori=%d rot=%d° | dec %.1fms | net %.1fms | enc %.1fms | drop %llu | bat %s%s | therm %s",
           s->rawOri.load(), appliedDeg, dms, ow >= 0 ? ow : 0.0, double(s->phoneEncodeUs.load()) / 1000.0,
           (unsigned long long)s->dropped.load(),
           bat <= 100 ? (std::to_string(bat) + "%").c_str() : "?", s->phoneCharging ? "+" : "", th);

  { std::lock_guard<std::mutex> lk(gHudM); gHudText = std::string(l1) + "\n" + (notice.empty() ? std::string(l2) : notice); }
  if (!set.obsClean) {
    SetWindowTextW(h, utf8ToWide(std::string("ScreenShare Pro | ") + l1).c_str());
  }
  updateHudPos();
}

static LRESULT CALLBACK hudProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_PAINT) {
    PAINTSTRUCT ps{}; HDC dc = BeginPaint(h, &ps);
    RECT rc{}; GetClientRect(h, &rc);
    HBRUSH bg = CreateSolidBrush(RGB(16, 18, 24)); FillRect(dc, &rc, bg); DeleteObject(bg);
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(65, 80, 115));
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, 0, 0, rc.right, rc.bottom);
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(pen);
    SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(235, 242, 255));
    HFONT f = CreateFontW(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, f);
    std::string txt; { std::lock_guard<std::mutex> lk(gHudM); txt = gHudText; }
    RECT tr{10, 6, rc.right - 8, rc.bottom - 4};
    std::wstring wtxt = utf8ToWide(txt);
    DrawTextW(dc, wtxt.c_str(), -1, &tr, DT_LEFT | DT_WORDBREAK);
    SelectObject(dc, of); DeleteObject(f); EndPaint(h, &ps); return 0;
  }
  return DefWindowProc(h, m, w, l);
}

// ---------------- Complete Dark Control Panel (S / Tab) ----------------
enum : int {
  IDC_ENGINE = 201, IDC_CODEC, IDC_RES, IDC_FPS, IDC_LATENCY, IDC_BITRATE,
  IDC_COLOR, IDC_SHARPEN, IDC_ROTMODE, IDC_BGMODE, IDC_BEZEL, IDC_FLIPH,
  IDC_OBSMODE, IDC_OBSCLEAN, IDC_SPOUT, IDC_VCAM, IDC_MJPEG,
  IDC_APPAUDIO, IDC_MICAUDIO, IDC_MUTE, IDC_APPVOL, IDC_MICVOL, IDC_ADELAY,
  IDC_USB, IDC_LAN, IDC_OVERLAY, IDC_TOP, IDC_APPROVAL, IDC_SS_PIN,
  IDC_AIRPLAY_4K, IDC_BTN_AIRPLAY_DL, IDC_BTN_AIRPLAY_START, IDC_BTN_AIRPLAY_STOP,
  IDC_BTN_QT_GUIDE, IDC_BTN_VCAM_REG, IDC_BTN_VCAM_UNREG, IDC_BTN_SPOUT_DL,
  IDC_APPLY, IDC_CLOSE
};
static HWND cEngine, cCodec, cRes, cFps, cLat, cBr, cCol, cSharp, cRot, cBg, cBezel, cFlip;
static HWND cObsMode, cObsClean, cSpout, cVcam, cMjpeg;
static HWND cAppA, cMicA, cMute, cAppVol, cMicVol, cADelay;
static HWND cUsb, cLan, cOverlay, cTop, cAppr, cPin, cAp4k;
static HBRUSH gDarkBg = nullptr;

static void applySettingsFromUi() {
  {
    std::lock_guard<std::mutex> lk(gSetM);
    gSet.engine = int(SendMessageW(cEngine, CB_GETCURSEL, 0, 0));
    gSet.codec = (SendMessageW(cCodec, CB_GETCURSEL, 0, 0) == 0) ? 2 : 1;
    int ri = int(SendMessageW(cRes, CB_GETCURSEL, 0, 0));
    gSet.maxEdge = (ri == 1) ? 2560 : (ri == 2) ? 1920 : (ri == 3) ? 1280 : 0;
    int fi = int(SendMessageW(cFps, CB_GETCURSEL, 0, 0));
    gSet.fps = (fi == 0) ? 30 : (fi == 2) ? 120 : 60;
    gSet.latencyMode = std::clamp(int(SendMessageW(cLat, CB_GETCURSEL, 0, 0)), 0, 2);
    wchar_t b[64]{};
    GetWindowTextW(cBr, b, 64); gSet.bitrateMbps = std::clamp(_wtoi(b), 5, 100);
    gSet.colorMode = std::clamp(int(SendMessageW(cCol, CB_GETCURSEL, 0, 0)), 0, 2);
    gSet.sharpen = std::clamp(int(SendMessageW(cSharp, CB_GETCURSEL, 0, 0)), 0, 2);
    gSet.rotMode = std::clamp(int(SendMessageW(cRot, CB_GETCURSEL, 0, 0)), 0, 5);
    gSet.bgMode = std::clamp(int(SendMessageW(cBg, CB_GETCURSEL, 0, 0)), 0, 3);
    gSet.bezelFrame = SendMessageW(cBezel, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.flipH = SendMessageW(cFlip, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.obsCompatMode = std::clamp(int(SendMessageW(cObsMode, CB_GETCURSEL, 0, 0)), 0, 2);
    gSet.obsClean = SendMessageW(cObsClean, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.spoutEnabled = SendMessageW(cSpout, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.vcamEnabled = SendMessageW(cVcam, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.mjpegEnabled = SendMessageW(cMjpeg, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.appAudio = SendMessageW(cAppA, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.micAudio = SendMessageW(cMicA, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.mute = SendMessageW(cMute, BM_GETCHECK, 0, 0) == BST_CHECKED;
    GetWindowTextW(cAppVol, b, 64); gSet.appVol = std::clamp(_wtoi(b), 0, 100);
    GetWindowTextW(cMicVol, b, 64); gSet.micVol = std::clamp(_wtoi(b), 0, 100);
    GetWindowTextW(cADelay, b, 64); gSet.audioDelayMs = std::clamp(_wtoi(b), 0, 250);
    gSet.usbEnabled = SendMessageW(cUsb, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.lanEnabled = SendMessageW(cLan, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.showOverlay = SendMessageW(cOverlay, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.alwaysOnTop = SendMessageW(cTop, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.requireApproval = SendMessageW(cAppr, BM_GETCHECK, 0, 0) == BST_CHECKED;
    gSet.airplay4k = SendMessageW(cAp4k, BM_GETCHECK, 0, 0) == BST_CHECKED;
    GetWindowTextW(cPin, b, 64); gSet.pin = wideToUtf8(b);
    gSet.save();
  }
  applyLiveSettingsToSubsystems();
  applyObsCleanMode(gWnd);
  updateHudPos();
  broadcastQuality();
  setNotice("Settings applied & pushed to iPhone");
  renderNow();
}

static LRESULT CALLBACK settingsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
      HDC dc = reinterpret_cast<HDC>(w);
      SetTextColor(dc, RGB(230, 236, 248));
      SetBkColor(dc, RGB(30, 33, 44));
      if (!gDarkBg) gDarkBg = CreateSolidBrush(RGB(22, 24, 32));
      return reinterpret_cast<LRESULT>(gDarkBg);
    }
    case WM_ERASEBKGND: {
      HDC dc = reinterpret_cast<HDC>(w);
      RECT rc{}; GetClientRect(h, &rc);
      if (!gDarkBg) gDarkBg = CreateSolidBrush(RGB(22, 24, 32));
      FillRect(dc, &rc, gDarkBg);
      return 1;
    }
    case WM_COMMAND: {
      switch (LOWORD(w)) {
        case IDC_APPLY: applySettingsFromUi(); break;
        case IDC_CLOSE: DestroyWindow(h); break;
        case IDC_BTN_AIRPLAY_DL: SidecarManager::downloadUxPlayAsync(); break;
        case IDC_BTN_AIRPLAY_START: {
          Settings s; { std::lock_guard<std::mutex> lk(gSetM); s = gSet; }
          if (!gSidecar.startUxPlay(s.airplayName, s.airplay4k, s.airplayFps, s.pin, s.mute)) {
            MessageBoxW(h, L"AirPlay 2 engine (uxplay.exe) is not downloaded yet.\nClick 'Download AirPlay 2' first.",
                        L"AirPlay 2 (UxPlay)", MB_ICONINFORMATION);
          } else {
            setNotice("AirPlay 2 running — cast from iPhone Control Center!");
          }
          break;
        }
        case IDC_BTN_AIRPLAY_STOP: gSidecar.stopUxPlay(); setNotice("AirPlay 2 stopped"); break;
        case IDC_BTN_QT_GUIDE: SidecarManager::openQuickTimeUsbGuide(); break;
        case IDC_BTN_VCAM_REG:
          if (!VCamWriter::isDllPresent())
            MessageBoxW(h, L"ScreenShareVCam.dll must be in the same folder as ScreenShareReceiver.exe.", L"Virtual Camera", MB_ICONWARNING);
          else VCamWriter::registerDll(true);
          break;
        case IDC_BTN_VCAM_UNREG: VCamWriter::registerDll(false); break;
        case IDC_BTN_SPOUT_DL: SidecarManager::openSpoutPluginPage(); break;
      }
      return 0;
    }
    case WM_DESTROY: gSettingsWnd = nullptr; return 0;
  }
  return DefWindowProc(h, m, w, l);
}

static void showSettingsWindow() {
  if (gSettingsWnd) { SetForegroundWindow(gSettingsWnd); return; }
  HINSTANCE hi = GetModuleHandleW(nullptr);
  gSettingsWnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"SSSettingsV2", L"ScreenShare Pro v2.0 — All Engines, OBS & Quality Controls",
                                 WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                                 CW_USEDEFAULT, CW_USEDEFAULT, 760, 620, gWnd, nullptr, hi, nullptr);
  BOOL dark = TRUE;
  DwmSetWindowAttribute(gSettingsWnd, DWMWA_USE_IMMUTABLE_DARK_MODE, &dark, sizeof(dark));

  HFONT f = CreateFontW(14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD st, int x, int y, int w, int hh, int id = 0) {
    HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | st, x, y, w, hh, gSettingsWnd,
                             reinterpret_cast<HMENU>(intptr_t(id)), hi, nullptr);
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    return c;
  };
  auto cbAdd = [&](HWND cb, std::initializer_list<const wchar_t*> items, int sel) {
    for (auto* it : items) SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it));
    SendMessageW(cb, CB_SETCURSEL, sel, 0);
  };

  Settings s; { std::lock_guard<std::mutex> lk(gSetM); s = gSet; }

  // LEFT COLUMN: Engines + Encoding + Orientation
  int lx = 16, y = 14;
  mk(L"STATIC", L"ENGINE SWITCHER (Choose Mirroring Method):", 0, lx, y, 340, 18); y += 22;
  cEngine = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx, y, 336, 120, IDC_ENGINE);
  cbAdd(cEngine, {
      L"Engine 1: ScreenShare App (USB-C usbmuxd + Wi-Fi)",
      L"Engine 2: AirPlay 2 (UxPlay 4K HEVC, NO IPA!)",
      L"Engine 3: QuickTime USB (No-App, WinUSB driver)"}, s.engine); y += 28;
  mk(L"BUTTON", L"Download AirPlay 2", 0, lx, y, 120, 24, IDC_BTN_AIRPLAY_DL);
  mk(L"BUTTON", L"Start AirPlay", 0, lx + 124, y, 92, 24, IDC_BTN_AIRPLAY_START);
  mk(L"BUTTON", L"Stop", 0, lx + 220, y, 48, 24, IDC_BTN_AIRPLAY_STOP);
  cAp4k = mk(L"BUTTON", L"4K", BS_AUTOCHECKBOX, lx + 276, y + 2, 56, 20, IDC_AIRPLAY_4K);
  SendMessageW(cAp4k, BM_SETCHECK, s.airplay4k ? BST_CHECKED : BST_UNCHECKED, 0); y += 28;
  mk(L"BUTTON", L"QuickTime USB (no-app, bypasses 50MB/1920px cap) Guide", 0, lx, y, 336, 24, IDC_BTN_QT_GUIDE); y += 34;

  mk(L"STATIC", L"VIDEO & ENCODING (Synced live with iPhone .ipa):", 0, lx, y, 340, 18); y += 22;
  mk(L"STATIC", L"Codec:", 0, lx, y + 3, 120, 20);
  cCodec = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx + 126, y, 210, 90, IDC_CODEC);
  cbAdd(cCodec, {L"HEVC / H.265 (Best Quality)", L"H.264 (Max Compatibility)"}, s.codec == 2 ? 0 : 1); y += 28;

  mk(L"STATIC", L"Max Resolution:", 0, lx, y + 3, 120, 20);
  cRes = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx + 126, y, 210, 120, IDC_RES);
  cbAdd(cRes, {L"Max / Native (iOS replayd cap)", L"2560p (QHD+)", L"1920p (1080p)", L"1280p (720p)"},
        s.maxEdge == 2560 ? 1 : s.maxEdge == 1920 ? 2 : s.maxEdge == 1280 ? 3 : 0); y += 28;

  mk(L"STATIC", L"Target FPS:", 0, lx, y + 3, 120, 20);
  cFps = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx + 126, y, 210, 100, IDC_FPS);
  cbAdd(cFps, {L"30 fps", L"60 fps (Apple iOS limit)", L"120 fps (Experimental request)"},
        s.fps <= 30 ? 0 : s.fps >= 90 ? 2 : 1); y += 28;

  mk(L"STATIC", L"Latency Mode:", 0, lx, y + 3, 120, 20);
  cLat = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx + 126, y, 210, 100, IDC_LATENCY);
  cbAdd(cLat, {L"Ultra-Low (Zero B-frames, Q=2)", L"Balanced (Q=6)", L"Smooth Wi-Fi (Q=12 buffer)"}, s.latencyMode); y += 28;

  mk(L"STATIC", L"Bitrate (5-100 Mbps):", 0, lx, y + 3, 126, 20);
  cBr = mk(L"EDIT", std::to_wstring(s.bitrateMbps).c_str(), WS_BORDER | ES_NUMBER, lx + 126, y, 80, 22, IDC_BITRATE); y += 28;

  mk(L"STATIC", L"Color Range:", 0, lx, y + 3, 120, 20);
  cCol = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx + 126, y, 210, 100, IDC_COLOR);
  cbAdd(cCol, {L"Auto (from iPhone)", L"Full (0-255)", L"Limited (16-235)"}, s.colorMode); y += 28;

  mk(L"STATIC", L"Sharpening (CAS):", 0, lx, y + 3, 120, 20);
  cSharp = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx + 126, y, 210, 100, IDC_SHARPEN);
  cbAdd(cSharp, {L"Off", L"Subtle (Recommended)", L"Crisp"}, s.sharpen); y += 34;

  mk(L"STATIC", L"ORIENTATION & APPEARANCE:", 0, lx, y, 340, 18); y += 22;
  mk(L"STATIC", L"Rotation Fix:", 0, lx, y + 3, 120, 20);
  cRot = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx + 126, y, 210, 150, IDC_ROTMODE);
  cbAdd(cRot, {L"Auto (Fixed landscape!)", L"Invert Landscape 180 deg", L"Force 0 deg", L"Force 90 deg", L"Force 180 deg", L"Force 270 deg"}, s.rotMode); y += 28;

  mk(L"STATIC", L"Background / Key:", 0, lx, y + 3, 120, 20);
  cBg = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, lx + 126, y, 210, 120, IDC_BGMODE);
  cbAdd(cBg, {L"Dark Slate", L"Pure Black", L"Chroma Green (#00FF00)", L"Chroma Magenta (#FF00FF)"}, s.bgMode); y += 28;

  cBezel = mk(L"BUTTON", L"Rounded Phone Bezel", BS_AUTOCHECKBOX, lx, y, 168, 22, IDC_BEZEL);
  SendMessageW(cBezel, BM_SETCHECK, s.bezelFrame ? BST_CHECKED : BST_UNCHECKED, 0);
  cFlip = mk(L"BUTTON", L"Mirror Horizontal (F)", BS_AUTOCHECKBOX, lx + 172, y, 164, 22, IDC_FLIPH);
  SendMessageW(cFlip, BM_SETCHECK, s.flipH ? BST_CHECKED : BST_UNCHECKED, 0); y += 30;

  // RIGHT COLUMN: OBS Modes + Audio + Transport + Security
  int rx = 384; y = 14;
  mk(L"STATIC", L"OBS STUDIO IMPORT MODES (All 3 + MJPEG!):", 0, rx, y, 345, 18); y += 22;
  mk(L"STATIC", L"Window Mode:", 0, rx, y + 3, 102, 20);
  cObsMode = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, rx + 104, y, 240, 110, IDC_OBSMODE);
  cbAdd(cObsMode, {
      L"D3D11 Flip (no tearing, OBS WGC-safe)",
      L"BitBlt-Safe GDI (ALL OBS Window Modes!)",
      L"Tearing Mode (lowest preview lag)"}, s.obsCompatMode); y += 28;

  cObsClean = mk(L"BUTTON", L"OBS Clean Mode (F8: title='ScreenShare OBS', no HUD)", BS_AUTOCHECKBOX, rx, y, 345, 20, IDC_OBSCLEAN);
  SendMessageW(cObsClean, BM_SETCHECK, s.obsClean ? BST_CHECKED : BST_UNCHECKED, 0); y += 24;
  cSpout = mk(L"BUTTON", L"Spout2 GPU Sender (0% CPU, <0.05ms, name='ScreenShare Pro')", BS_AUTOCHECKBOX, rx, y, 345, 20, IDC_SPOUT);
  SendMessageW(cSpout, BM_SETCHECK, s.spoutEnabled ? BST_CHECKED : BST_UNCHECKED, 0); y += 22;
  mk(L"BUTTON", L"Get OBS-Spout2-Plugin", 0, rx + 18, y, 165, 22, IDC_BTN_SPOUT_DL); y += 28;

  cVcam = mk(L"BUTTON", L"Virtual Camera ('ScreenShare Virtual Camera')", BS_AUTOCHECKBOX, rx, y, 345, 20, IDC_VCAM);
  SendMessageW(cVcam, BM_SETCHECK, s.vcamEnabled ? BST_CHECKED : BST_UNCHECKED, 0); y += 22;
  mk(L"BUTTON", L"Register VCam (Admin)", 0, rx + 18, y, 155, 22, IDC_BTN_VCAM_REG);
  mk(L"BUTTON", L"Unregister", 0, rx + 180, y, 90, 22, IDC_BTN_VCAM_UNREG); y += 28;

  cMjpeg = mk(L"BUTTON", L"HTTP MJPEG Stream (http://127.0.0.1:5008/stream)", BS_AUTOCHECKBOX, rx, y, 345, 20, IDC_MJPEG);
  SendMessageW(cMjpeg, BM_SETCHECK, s.mjpegEnabled ? BST_CHECKED : BST_UNCHECKED, 0); y += 30;

  mk(L"STATIC", L"AUDIO & OBS LIP-SYNC:", 0, rx, y, 345, 18); y += 22;
  cAppA = mk(L"BUTTON", L"App/Game Audio", BS_AUTOCHECKBOX, rx, y, 130, 20, IDC_APPAUDIO);
  SendMessageW(cAppA, BM_SETCHECK, s.appAudio ? BST_CHECKED : BST_UNCHECKED, 0);
  cMicA = mk(L"BUTTON", L"iPhone Mic", BS_AUTOCHECKBOX, rx + 135, y, 100, 20, IDC_MICAUDIO);
  SendMessageW(cMicA, BM_SETCHECK, s.micAudio ? BST_CHECKED : BST_UNCHECKED, 0);
  cMute = mk(L"BUTTON", L"Mute (A)", BS_AUTOCHECKBOX, rx + 240, y, 90, 20, IDC_MUTE);
  SendMessageW(cMute, BM_SETCHECK, s.mute ? BST_CHECKED : BST_UNCHECKED, 0); y += 26;

  mk(L"STATIC", L"App %:", 0, rx, y + 3, 46, 20);
  cAppVol = mk(L"EDIT", std::to_wstring(s.appVol).c_str(), WS_BORDER | ES_NUMBER, rx + 46, y, 48, 22, IDC_APPVOL);
  mk(L"STATIC", L"Mic %:", 0, rx + 106, y + 3, 46, 20);
  cMicVol = mk(L"EDIT", std::to_wstring(s.micVol).c_str(), WS_BORDER | ES_NUMBER, rx + 152, y, 48, 22, IDC_MICVOL);
  mk(L"STATIC", L"Delay ms:", 0, rx + 210, y + 3, 62, 20);
  cADelay = mk(L"EDIT", std::to_wstring(s.audioDelayMs).c_str(), WS_BORDER | ES_NUMBER, rx + 274, y, 56, 22, IDC_ADELAY); y += 34;

  mk(L"STATIC", L"CONNECTION & SECURITY:", 0, rx, y, 345, 18); y += 22;
  cUsb = mk(L"BUTTON", L"USB-C (usbmuxd)", BS_AUTOCHECKBOX, rx, y, 160, 20, IDC_USB);
  SendMessageW(cUsb, BM_SETCHECK, s.usbEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
  cLan = mk(L"BUTTON", L"Wi-Fi / LAN", BS_AUTOCHECKBOX, rx + 170, y, 150, 20, IDC_LAN);
  SendMessageW(cLan, BM_SETCHECK, s.lanEnabled ? BST_CHECKED : BST_UNCHECKED, 0); y += 24;
  cOverlay = mk(L"BUTTON", L"Stats HUD (F10)", BS_AUTOCHECKBOX, rx, y, 160, 20, IDC_OVERLAY);
  SendMessageW(cOverlay, BM_SETCHECK, s.showOverlay ? BST_CHECKED : BST_UNCHECKED, 0);
  cTop = mk(L"BUTTON", L"Always on Top (T)", BS_AUTOCHECKBOX, rx + 170, y, 150, 20, IDC_TOP);
  SendMessageW(cTop, BM_SETCHECK, s.alwaysOnTop ? BST_CHECKED : BST_UNCHECKED, 0); y += 24;
  cAppr = mk(L"BUTTON", L"Ask Approval (LAN)", BS_AUTOCHECKBOX, rx, y, 160, 20, IDC_APPROVAL);
  SendMessageW(cAppr, BM_SETCHECK, s.requireApproval ? BST_CHECKED : BST_UNCHECKED, 0); y += 26;
  mk(L"STATIC", L"LAN Pairing PIN:", 0, rx, y + 3, 120, 20);
  cPin = mk(L"EDIT", utf8ToWide(s.pin).c_str(), WS_BORDER, rx + 124, y, 206, 22, IDC_SS_PIN);

  // FOOTER: Honest Apple limits note + Apply / Close
  mk(L"STATIC",
     L"Apple OS Limits: All iPhones hard-cap ReplayKit, AirPlay, and USB-C HDMI at 60 fps max (no 120 fps output from iOS). "
     L"ReplayKit caps Broadcast Extensions at ~1920px & 50 MB RAM; AirPlay 2 supports up to 4K HEVC; QuickTime USB bypasses ReplayKit.",
     0, 16, 488, 712, 34);

  mk(L"BUTTON", L"Apply All & Push Live to iPhone", BS_DEFPUSHBUTTON, 16, 530, 320, 34, IDC_APPLY);
  mk(L"BUTTON", L"Close", 0, 356, 530, 140, 34, IDC_CLOSE);
}

// ---------------- Right-Click Context Menu ----------------
enum : UINT {
  IDM_SETTINGS = 3001, IDM_OBS_CLEAN, IDM_OVERLAY, IDM_FULLSCREEN, IDM_TOP,
  IDM_REC, IDM_SHOT, IDM_OPEN_VID, IDM_KEYFRAME, IDM_MUTE, IDM_FLIP,
  IDM_ROT_AUTO, IDM_ROT_INV, IDM_ROT_NEXT,
  IDM_OBS_FLIP, IDM_OBS_GDI, IDM_SPOUT, IDM_VCAM, IDM_MJPEG,
  IDM_SCALE_FIT, IDM_SCALE_CROP, IDM_SCALE_STRETCH, IDM_SCALE_ORIG,
  IDM_GRID, IDM_RESET, IDM_COPY_IP
};

static void showContextMenu(HWND h, int sx, int sy) {
  Settings s; { std::lock_guard<std::mutex> lk(gSetM); s = gSet; }
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING, IDM_SETTINGS, L"All Settings, Engines & OBS Guide... (S)");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (s.obsClean ? MF_CHECKED : 0), IDM_OBS_CLEAN, L"OBS Clean Capture Mode (F8)");
  AppendMenuW(m, MF_STRING | (s.obsCompatMode == 0 ? MF_CHECKED : 0), IDM_OBS_FLIP, L"OBS Render: D3D11 Flip (WGC-safe)");
  AppendMenuW(m, MF_STRING | (s.obsCompatMode == 1 ? MF_CHECKED : 0), IDM_OBS_GDI, L"OBS Render: BitBlt-Safe GDI (All Modes)");
  AppendMenuW(m, MF_STRING | (s.spoutEnabled ? MF_CHECKED : 0), IDM_SPOUT, L"Spout2 GPU Output ('ScreenShare Pro')");
  AppendMenuW(m, MF_STRING | (s.vcamEnabled ? MF_CHECKED : 0), IDM_VCAM, L"Virtual Camera Output");
  AppendMenuW(m, MF_STRING | (s.mjpegEnabled ? MF_CHECKED : 0), IDM_MJPEG, L"HTTP MJPEG Stream (:5008)");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (s.rotMode == 0 ? MF_CHECKED : 0), IDM_ROT_AUTO, L"Rotation: Auto (Fixed Landscape)");
  AppendMenuW(m, MF_STRING | (s.rotMode == 1 ? MF_CHECKED : 0), IDM_ROT_INV, L"Rotation: Invert Landscape 180°");
  AppendMenuW(m, MF_STRING, IDM_ROT_NEXT, L"Rotate Manual +90° (R)");
  AppendMenuW(m, MF_STRING | (s.flipH ? MF_CHECKED : 0), IDM_FLIP, L"Mirror Horizontal (F)");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (s.showOverlay ? MF_CHECKED : 0), IDM_OVERLAY, L"Stats HUD (F10)");
  AppendMenuW(m, MF_STRING | (s.alwaysOnTop ? MF_CHECKED : 0), IDM_TOP, L"Always on Top (T)");
  AppendMenuW(m, MF_STRING | (gFull ? MF_CHECKED : 0), IDM_FULLSCREEN, L"Fullscreen (F11)");
  AppendMenuW(m, MF_STRING | (gRecordReq.load() ? MF_CHECKED : 0), IDM_REC, L"Record MKV (F9)");
  AppendMenuW(m, MF_STRING, IDM_SHOT, L"Save Screenshot PNG (F12)");
  AppendMenuW(m, MF_STRING, IDM_OPEN_VID, L"Open Videos Folder");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING | (s.mute ? MF_CHECKED : 0), IDM_MUTE, L"Mute Audio (A)");
  AppendMenuW(m, MF_STRING, IDM_KEYFRAME, L"Force Keyframe (K)");
  AppendMenuW(m, MF_STRING, IDM_GRID, L"Multi-Device Grid (G)");
  AppendMenuW(m, MF_STRING | (s.scaleMode == 0 ? MF_CHECKED : 0), IDM_SCALE_FIT, L"Scale: Fit");
  AppendMenuW(m, MF_STRING | (s.scaleMode == 2 ? MF_CHECKED : 0), IDM_SCALE_CROP, L"Scale: Fill / Crop");
  AppendMenuW(m, MF_STRING | (s.scaleMode == 1 ? MF_CHECKED : 0), IDM_SCALE_STRETCH, L"Scale: Stretch");
  AppendMenuW(m, MF_STRING | (s.scaleMode == 3 ? MF_CHECKED : 0), IDM_SCALE_ORIG, L"Scale: 1:1 Original");
  AppendMenuW(m, MF_STRING, IDM_RESET, L"Reset View (0)");
  AppendMenuW(m, MF_STRING, IDM_COPY_IP, L"Copy PC IP Address");

  UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, 0, h, nullptr);
  DestroyMenu(m);
  if (!cmd) return;

  {
    std::lock_guard<std::mutex> lk(gSetM);
    switch (cmd) {
      case IDM_OBS_CLEAN: gSet.obsClean = !gSet.obsClean; break;
      case IDM_OBS_FLIP: gSet.obsCompatMode = 0; break;
      case IDM_OBS_GDI: gSet.obsCompatMode = 1; break;
      case IDM_SPOUT: gSet.spoutEnabled = !gSet.spoutEnabled; break;
      case IDM_VCAM: gSet.vcamEnabled = !gSet.vcamEnabled; break;
      case IDM_MJPEG: gSet.mjpegEnabled = !gSet.mjpegEnabled; break;
      case IDM_ROT_AUTO: gSet.rotMode = 0; break;
      case IDM_ROT_INV: gSet.rotMode = 1; break;
      case IDM_ROT_NEXT: gSet.rotMode = (gSet.rotMode >= 2 && gSet.rotMode <= 5) ? (2 + ((gSet.rotMode - 2 + 1) & 3)) : 3; break;
      case IDM_FLIP: gSet.flipH = !gSet.flipH; break;
      case IDM_OVERLAY: gSet.showOverlay = !gSet.showOverlay; break;
      case IDM_TOP: gSet.alwaysOnTop = !gSet.alwaysOnTop; break;
      case IDM_MUTE: gSet.mute = !gSet.mute; break;
      case IDM_SCALE_FIT: gSet.scaleMode = 0; break;
      case IDM_SCALE_STRETCH: gSet.scaleMode = 1; break;
      case IDM_SCALE_CROP: gSet.scaleMode = 2; break;
      case IDM_SCALE_ORIG: gSet.scaleMode = 3; break;
      case IDM_RESET: gSet.rotMode = 0; gSet.flipH = false; gSet.scaleMode = 0; gR.zoom = 1; gR.panX = gR.panY = 0; gFocusIdx = -1; break;
    }
    gSet.save();
  }
  if (cmd == IDM_SETTINGS) { showSettingsWindow(); return; }
  if (cmd == IDM_FULLSCREEN) toggleFullscreen(h);
  if (cmd == IDM_REC) gRecordReq = !gRecordReq.load();
  if (cmd == IDM_KEYFRAME) broadcastKeyframe();
  if (cmd == IDM_GRID) gFocusIdx = -1;
  if (cmd == IDM_SHOT) {
    std::lock_guard<std::mutex> lk(gSessM);
    if (!gSessions.empty()) gSessions[std::clamp(gFocusIdx.load(), 0, int(gSessions.size()) - 1)]->wantScreenshot = true;
  }
  if (cmd == IDM_OPEN_VID) {
    std::wstring d = knownFolder(FOLDERID_Videos, L"ScreenShare");
    ShellExecuteW(nullptr, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  }
  if (cmd == IDM_COPY_IP) {
    auto ips = getLanIps();
    if (!ips.empty() && OpenClipboard(h)) {
      EmptyClipboard();
      std::string ip = ips[0];
      HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, ip.size() + 1);
      if (hg) { memcpy(GlobalLock(hg), ip.c_str(), ip.size() + 1); GlobalUnlock(hg); SetClipboardData(CF_TEXT, hg); }
      CloseClipboard();
      setNotice("Copied IP: " + ip);
    }
  }
  applyLiveSettingsToSubsystems();
  applyObsCleanMode(h);
  updateHudPos();
  renderNow();
}

static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_SIZE:
      if (w != SIZE_MINIMIZED) { gR.resize(LOWORD(l), HIWORD(l)); renderNow(); }
      updateHudPos(); return 0;
    case WM_MOVE: updateHudPos(); return 0;
    case WM_APP:
    case WM_PAINT: renderNow(); ValidateRect(h, nullptr); return 0;
    case WM_APP + 1: updateStatsAndTitle(h); renderNow(); return 0;
    case WM_TIMER: updateStatsAndTitle(h); return 0;
    case WM_CONTEXTMENU: {
      POINT pt{short(LOWORD(l)), short(HIWORD(l))};
      if (pt.x == -1 && pt.y == -1) { pt = {40, 40}; ClientToScreen(h, &pt); }
      showContextMenu(h, pt.x, pt.y); return 0;
    }
    case WM_LBUTTONDBLCLK: toggleFullscreen(h); return 0;
    case WM_LBUTTONDOWN: {
      POINT pt{short(LOWORD(l)), short(HIWORD(l))};
      if (gLastTiles.size() > 1 && gFocusIdx.load() < 0) {
        for (size_t i = 0; i < gLastTiles.size(); ++i)
          if (PtInRect(&gLastTiles[i].rect, pt)) { gFocusIdx = int(i); renderNow(); return 0; }
      }
      gDragging = true; gDragLast = pt; SetCapture(h); return 0;
    }
    case WM_MOUSEMOVE:
      if (gDragging && gR.zoom > 1.0f) {
        POINT pt{short(LOWORD(l)), short(HIWORD(l))};
        gR.panX += float(pt.x - gDragLast.x); gR.panY += float(pt.y - gDragLast.y);
        gDragLast = pt; renderNow();
      }
      return 0;
    case WM_LBUTTONUP: if (gDragging) { gDragging = false; ReleaseCapture(); } return 0;
    case WM_MOUSEWHEEL: {
      short d = GET_WHEEL_DELTA_WPARAM(w);
      gR.zoom = std::clamp(gR.zoom * (d > 0 ? 1.12f : 1.0f / 1.12f), 0.25f, 8.0f);
      if (gR.zoom <= 1.0f) { gR.panX = gR.panY = 0.0f; }
      renderNow(); return 0;
    }
    case WM_KEYDOWN:
      if (w == VK_F11 || w == VK_RETURN) toggleFullscreen(h);
      else if (w == VK_ESCAPE && gFull) toggleFullscreen(h);
      else if (w == 'M') { std::lock_guard<std::mutex> lk(gSetM); gSet.scaleMode = (gSet.scaleMode + 1) & 3; gSet.save(); applyLiveSettingsToSubsystems(); }
      else if (w == 'R') { std::lock_guard<std::mutex> lk(gSetM); gSet.rotMode = (gSet.rotMode >= 2 && gSet.rotMode <= 5) ? (2 + ((gSet.rotMode - 2 + 1) & 3)) : 3; gSet.save(); applyLiveSettingsToSubsystems(); }
      else if (w == 'F') { std::lock_guard<std::mutex> lk(gSetM); gSet.flipH = !gSet.flipH; gSet.save(); applyLiveSettingsToSubsystems(); }
      else if (w == '0') { std::lock_guard<std::mutex> lk(gSetM); gSet.rotMode = 0; gSet.flipH = false; gSet.scaleMode = 0; gSet.save(); gR.zoom = 1; gR.panX = gR.panY = 0; gFocusIdx = -1; applyLiveSettingsToSubsystems(); }
      else if (w == 'G') gFocusIdx = -1;
      else if (w >= '1' && w <= '4') gFocusIdx = int(w - '1');
      else if (w == 'T') { std::lock_guard<std::mutex> lk(gSetM); gSet.alwaysOnTop = !gSet.alwaysOnTop; gSet.save(); applyTopMost(h); }
      else if (w == 'A') { std::lock_guard<std::mutex> lk(gSetM); gSet.mute = !gSet.mute; gSet.save(); applyLiveSettingsToSubsystems(); }
      else if (w == 'K') { broadcastKeyframe(); setNotice("Keyframe requested"); }
      else if (w == 'S' || w == VK_TAB) { showSettingsWindow(); return 0; }
      else if (w == VK_F8) { std::lock_guard<std::mutex> lk(gSetM); gSet.obsClean = !gSet.obsClean; gSet.save(); applyObsCleanMode(h); updateHudPos(); }
      else if (w == VK_F9) gRecordReq = !gRecordReq.load();
      else if (w == VK_F10) { std::lock_guard<std::mutex> lk(gSetM); gSet.showOverlay = !gSet.showOverlay; gSet.save(); updateHudPos(); }
      else if (w == VK_F12) {
        std::lock_guard<std::mutex> lk(gSessM);
        if (!gSessions.empty()) gSessions[std::clamp(gFocusIdx.load(), 0, int(gSessions.size()) - 1)]->wantScreenshot = true;
      }
      renderNow(); return 0;
    case WM_DESTROY: gQuit = true; PostQuitMessage(0); return 0;
  }
  return DefWindowProc(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE, LPSTR, int) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&icc);
  WSADATA wsa{}; WSAStartup(MAKEWORD(2, 2), &wsa);

  gSet.load();
  WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.style = CS_DBLCLKS; wc.lpfnWndProc = wndProc;
  wc.hInstance = hi; wc.lpszClassName = L"SSRecvMain"; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassExW(&wc);
  WNDCLASSEXW hwc{}; hwc.cbSize = sizeof(hwc); hwc.lpfnWndProc = hudProc;
  hwc.hInstance = hi; hwc.lpszClassName = L"SSRecvHud"; hwc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassExW(&hwc);
  WNDCLASSEXW swc{}; swc.cbSize = sizeof(swc); swc.lpfnWndProc = settingsProc;
  swc.hInstance = hi; swc.lpszClassName = L"SSSettingsV2"; swc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassExW(&swc);

  gWnd = CreateWindowExW(0, L"SSRecvMain", L"ScreenShare Pro v2.0", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                         CW_USEDEFAULT, CW_USEDEFAULT, 1120, 780, nullptr, nullptr, hi, nullptr);
  BOOL dark = TRUE; DwmSetWindowAttribute(gWnd, DWMWA_USE_IMMUTABLE_DARK_MODE, &dark, sizeof(dark));

  if (!gR.init(gWnd, gSet.obsCompatMode)) {
    MessageBoxW(nullptr, L"Direct3D 11 initialisation failed.", L"ScreenShare Pro", MB_ICONERROR);
    return 1;
  }

  gHudWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                            L"SSRecvHud", L"", WS_POPUP, 0, 0, 560, 52, gWnd, nullptr, hi, nullptr);
  SetLayeredWindowAttributes(gHudWnd, 0, 218, LWA_ALPHA);

  applyLiveSettingsToSubsystems();
  applyObsCleanMode(gWnd);
  updateHudPos();
  gAudio.start();

  SetTimer(gWnd, 1, 500, nullptr);
  std::thread lanT(lanListenerThread), bcnT(beaconThread), usbT(usbThread), prefsT(prefsSyncThread);

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }

  gQuit = true;
  gSidecar.stopUxPlay();
  {
    std::lock_guard<std::mutex> lk(gSessM);
    for (auto& s : gSessions) s->stopAndJoin();
    gSessions.clear();
  }
  if (lanT.joinable()) lanT.join();
  if (bcnT.joinable()) bcnT.join();
  if (usbT.joinable()) usbT.join();
  if (prefsT.joinable()) prefsT.join();
  gAudio.stop();
  gR.shutdown();
  if (gDarkBg) DeleteObject(gDarkBg);
  WSACleanup();
  CoUninitialize();
  return 0;
}
