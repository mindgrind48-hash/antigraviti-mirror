#include "ss/protocol.h"

#include <algorithm>
#include <cstring>

namespace ss {
namespace {
struct W {
  std::vector<uint8_t> b;
  void u8(uint8_t v) { b.push_back(v); }
  void u16(uint16_t v) { u8(v >> 8); u8(v & 0xFF); }
  void u32(uint32_t v) { u16(v >> 16); u16(v & 0xFFFF); }
  void u64(uint64_t v) { u32(uint32_t(v >> 32)); u32(uint32_t(v)); }
  void bytes(const uint8_t* p, size_t n) { if (n) b.insert(b.end(), p, p + n); }
};
struct R {
  const std::vector<uint8_t>& b;
  size_t o = 0;
  bool ok = true;
  size_t left() const { return b.size() - o; }
  bool need(size_t n) { if (left() < n) ok = false; return ok; }
  uint8_t u8() { if (!need(1)) return 0; return b[o++]; }
  uint16_t u16() { uint16_t h = u8(); return uint16_t((h << 8) | u8()); }
  uint32_t u32() { uint32_t h = u16(); return (h << 16) | u16(); }
  uint64_t u64() { uint64_t h = u32(); return (h << 32) | u32(); }
  std::vector<uint8_t> take(size_t n) {
    if (!need(n)) return {};
    std::vector<uint8_t> v(b.begin() + o, b.begin() + o + n);
    o += n;
    return v;
  }
};
bool validCodec(uint8_t c) { return c == 1 || c == 2; }
bool validAudioCodec(uint8_t c) { return c == 1; }
bool validAudioSource(uint8_t s) { return s == 0 || s == 1; }
}  // namespace

bool isKnownType(uint8_t t) {
  switch (t) {
    case 0x01: case 0x02: case 0x03: case 0x10: case 0x11: case 0x20: case 0x21:
    case 0x30: case 0x31: case 0x40: case 0x50: case 0x51: case 0x52: case 0x7F:
      return true;
  }
  return false;
}

std::vector<uint8_t> encodeFrame(Type type, uint32_t seq, uint32_t flags, const uint8_t* p, size_t n) {
  W w;
  w.b.reserve(kHeaderSize + n);
  w.u16(kMagic); w.u8(kVersion); w.u8(uint8_t(type));
  w.u32(uint32_t(n)); w.u32(seq); w.u32(flags);
  w.bytes(p, n);
  return std::move(w.b);
}

void StreamParser::feed(const uint8_t* d, size_t n) {
  if (failed_ || n == 0) return;
  if (off_ > 0 && off_ >= buf_.size() / 2) {  // compact
    buf_.erase(buf_.begin(), buf_.begin() + off_);
    off_ = 0;
  }
  buf_.insert(buf_.end(), d, d + n);
}

StreamParser::Status StreamParser::next(Frame& out) {
  if (failed_) return Status::Error;
  size_t avail = buf_.size() - off_;
  if (avail < kHeaderSize) return Status::NeedMore;
  const uint8_t* h = buf_.data() + off_;
  uint16_t magic = uint16_t((h[0] << 8) | h[1]);
  if (magic != kMagic) return fail("bad magic");
  if (h[2] != kVersion) return fail("unsupported version");
  if (!isKnownType(h[3])) return fail("unknown type");
  uint32_t len = (uint32_t(h[4]) << 24) | (uint32_t(h[5]) << 16) | (uint32_t(h[6]) << 8) | h[7];
  if (len > kMaxPayload) return fail("payload too large");
  uint32_t seq = (uint32_t(h[8]) << 24) | (uint32_t(h[9]) << 16) | (uint32_t(h[10]) << 8) | h[11];
  uint32_t flags = (uint32_t(h[12]) << 24) | (uint32_t(h[13]) << 16) | (uint32_t(h[14]) << 8) | h[15];
  if (avail < kHeaderSize + len) return Status::NeedMore;
  uint8_t t = h[3];
  if (seen_[t]) {
    int32_t delta = int32_t(seq - last_[t]);
    if (delta < 1 || delta > (1 << 20)) return fail("sequence out of window");
  }
  seen_[t] = true;
  last_[t] = seq;
  out.type = Type(t);
  out.seq = seq;
  out.flags = flags;
  out.payload.assign(h + kHeaderSize, h + kHeaderSize + len);
  off_ += kHeaderSize + len;
  return Status::Frame;
}

std::vector<uint8_t> encode(const Hello& m) {
  W w;
  w.u8(m.role); w.u16(m.protoMin); w.u16(m.protoMax); w.u8(m.codecMask);
  w.u16(m.maxW); w.u16(m.maxH); w.u8(m.maxFps);
  size_t n = std::min<size_t>(m.name.size(), 255);
  w.u8(uint8_t(n));
  w.bytes(reinterpret_cast<const uint8_t*>(m.name.data()), n);
  return std::move(w.b);
}
std::optional<Hello> decodeHello(const std::vector<uint8_t>& p) {
  R r{p};
  Hello m;
  m.role = r.u8(); m.protoMin = r.u16(); m.protoMax = r.u16(); m.codecMask = r.u8();
  m.maxW = r.u16(); m.maxH = r.u16(); m.maxFps = r.u8();
  uint8_t n = r.u8();
  auto s = r.take(n);
  if (!r.ok || r.left() != 0 || m.role > 1 || m.protoMin > m.protoMax) return std::nullopt;
  m.name.assign(s.begin(), s.end());
  return m;
}

std::vector<uint8_t> encode(const HelloAck& m) {
  W w;
  w.u8(m.version); w.u8(uint8_t(m.codec)); w.u16(m.width); w.u16(m.height); w.u8(m.fps); w.u32(m.bitrateKbps);
  return std::move(w.b);
}
std::optional<HelloAck> decodeHelloAck(const std::vector<uint8_t>& p) {
  R r{p};
  HelloAck m;
  m.version = r.u8();
  uint8_t c = r.u8();
  m.width = r.u16(); m.height = r.u16(); m.fps = r.u8(); m.bitrateKbps = r.u32();
  if (!r.ok || r.left() != 0 || !validCodec(c)) return std::nullopt;
  m.codec = Codec(c);
  return m;
}

std::vector<uint8_t> encode(const Auth& m) {
  W w;
  w.u8(uint8_t(m.stage)); w.u8(m.code);
  size_t n = std::min<size_t>(m.data.size(), 1024);
  w.u16(uint16_t(n));
  w.bytes(m.data.data(), n);
  return std::move(w.b);
}
std::optional<Auth> decodeAuth(const std::vector<uint8_t>& p) {
  R r{p};
  Auth m;
  uint8_t st = r.u8();
  m.code = r.u8();
  uint16_t n = r.u16();
  m.data = r.take(n);
  if (!r.ok || r.left() != 0 || st > 2 || n > 1024) return std::nullopt;
  m.stage = AuthStage(st);
  return m;
}

std::vector<uint8_t> encode(const VideoConfig& m) {
  W w;
  w.u8(uint8_t(m.codec)); w.u16(m.width); w.u16(m.height); w.u8(m.fps); w.u8(m.rotation);
  w.u16(uint16_t(std::min<size_t>(m.paramSets.size(), 65535)));
  w.bytes(m.paramSets.data(), std::min<size_t>(m.paramSets.size(), 65535));
  return std::move(w.b);
}
std::optional<VideoConfig> decodeVideoConfig(const std::vector<uint8_t>& p) {
  R r{p};
  VideoConfig m;
  uint8_t c = r.u8();
  m.width = r.u16(); m.height = r.u16(); m.fps = r.u8(); m.rotation = r.u8();
  uint16_t n = r.u16();
  m.paramSets = r.take(n);
  if (!r.ok || r.left() != 0 || !validCodec(c) || m.rotation > 3 || m.width == 0 || m.height == 0) return std::nullopt;
  m.codec = Codec(c);
  return m;
}

std::vector<uint8_t> encode(const VideoFrame& m) {
  W w;
  w.b.reserve(17 + m.data.size());
  w.u64(m.capturePtsNs); w.u64(m.sendTimeNs); w.u8(m.keyframe ? 1 : 0);
  w.bytes(m.data.data(), m.data.size());
  return std::move(w.b);
}
std::optional<VideoFrame> decodeVideoFrame(const std::vector<uint8_t>& p) {
  R r{p};
  VideoFrame m;
  m.capturePtsNs = r.u64(); m.sendTimeNs = r.u64();
  uint8_t k = r.u8();
  if (!r.ok || k > 1 || r.left() == 0) return std::nullopt;
  m.keyframe = k == 1;
  m.data = r.take(r.left());
  return m;
}

std::vector<uint8_t> encode(const AudioConfig& m) {
  W w;
  w.u8(uint8_t(m.codec)); w.u32(m.sampleRate); w.u8(m.channels); w.u8(uint8_t(m.source));
  return std::move(w.b);
}
std::optional<AudioConfig> decodeAudioConfig(const std::vector<uint8_t>& p) {
  R r{p};
  AudioConfig m;
  uint8_t c = r.u8(); m.sampleRate = r.u32(); m.channels = r.u8(); uint8_t s = r.u8();
  if (!r.ok || r.left() != 0 || !validAudioCodec(c) || !validAudioSource(s) ||
      m.sampleRate < 8000 || m.sampleRate > 192000 || m.channels < 1 || m.channels > 2) return std::nullopt;
  m.codec = AudioCodec(c);
  m.source = AudioSource(s);
  return m;
}

std::vector<uint8_t> encode(const AudioFrame& m) {
  W w;
  w.b.reserve(9 + m.data.size());
  w.u64(m.capturePtsNs); w.u8(uint8_t(m.source));
  w.bytes(m.data.data(), m.data.size());
  return std::move(w.b);
}
std::optional<AudioFrame> decodeAudioFrame(const std::vector<uint8_t>& p) {
  R r{p};
  AudioFrame m;
  m.capturePtsNs = r.u64();
  uint8_t s = r.u8();
  if (!r.ok || !validAudioSource(s) || r.left() == 0 || (r.left() % 2) != 0) return std::nullopt;
  m.source = AudioSource(s);
  m.data = r.take(r.left());
  return m;
}

std::vector<uint8_t> encode(const Ping& m) { W w; w.u64(m.t1); return std::move(w.b); }
std::optional<Ping> decodePing(const std::vector<uint8_t>& p) {
  R r{p}; Ping m; m.t1 = r.u64();
  if (!r.ok || r.left() != 0) return std::nullopt;
  return m;
}
std::vector<uint8_t> encode(const Pong& m) { W w; w.u64(m.t1); w.u64(m.t2); w.u64(m.t3); return std::move(w.b); }
std::optional<Pong> decodePong(const std::vector<uint8_t>& p) {
  R r{p}; Pong m; m.t1 = r.u64(); m.t2 = r.u64(); m.t3 = r.u64();
  if (!r.ok || r.left() != 0) return std::nullopt;
  return m;
}

std::vector<uint8_t> encode(const Stats& m) {
  W w;
  w.u16(m.encodeUs); w.u32(m.droppedFrames); w.u8(m.thermalState); w.u8(m.batteryPct); w.u8(m.charging);
  return std::move(w.b);
}
std::optional<Stats> decodeStats(const std::vector<uint8_t>& p) {
  R r{p}; Stats m;
  m.encodeUs = r.u16(); m.droppedFrames = r.u32();
  m.thermalState = r.u8(); m.batteryPct = r.u8(); m.charging = r.u8();
  if (!r.ok || r.left() != 0 || m.thermalState > 3 || (m.batteryPct > 100 && m.batteryPct != 255) || m.charging > 1)
    return std::nullopt;
  return m;
}

std::vector<uint8_t> encode(const SetQuality& m) {
  W w;
  w.u32(m.bitrateKbps); w.u16(m.maxEdge); w.u8(m.fps); w.u8(m.codec); w.u8(m.flags);
  return std::move(w.b);
}
std::optional<SetQuality> decodeSetQuality(const std::vector<uint8_t>& p) {
  R r{p}; SetQuality m;
  m.bitrateKbps = r.u32(); m.maxEdge = r.u16(); m.fps = r.u8(); m.codec = r.u8(); m.flags = r.u8();
  if (!r.ok || r.left() != 0 || m.codec > 2 || m.bitrateKbps < 500 || m.bitrateKbps > 150000 ||
      m.fps < 1 || m.fps > 240)
    return std::nullopt;
  return m;
}

std::vector<uint8_t> encode(const Orientation& m) {
  W w;
  w.u8(m.rotation); w.u16(m.width); w.u16(m.height);
  return std::move(w.b);
}
std::optional<Orientation> decodeOrientation(const std::vector<uint8_t>& p) {
  R r{p}; Orientation m;
  m.rotation = r.u8(); m.width = r.u16(); m.height = r.u16();
  if (!r.ok || r.left() != 0 || m.rotation > 3) return std::nullopt;
  return m;
}

std::vector<uint8_t> encode(const Bye& m) {
  W w; w.u16(m.code);
  w.bytes(reinterpret_cast<const uint8_t*>(m.message.data()), std::min<size_t>(m.message.size(), 1024));
  return std::move(w.b);
}
std::optional<Bye> decodeBye(const std::vector<uint8_t>& p) {
  R r{p}; Bye m; m.code = r.u16();
  if (!r.ok) return std::nullopt;
  auto s = r.take(r.left());
  m.message.assign(s.begin(), s.end());
  return m;
}

}  // namespace ss
