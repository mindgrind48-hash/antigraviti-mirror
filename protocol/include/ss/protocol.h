// Screen-share streaming protocol v1.1 (see docs/03-protocol-draft.md). Portable C++17, no dependencies.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ss {

constexpr uint16_t kMagic = 0x5353;
constexpr uint8_t kVersion = 1;
constexpr size_t kHeaderSize = 16;
constexpr uint32_t kMaxPayload = 16u * 1024u * 1024u;
constexpr uint16_t kDefaultTcpPort = 5005;
constexpr uint16_t kDefaultUdpBeaconPort = 5006;
constexpr uint16_t kDefaultUsbPort = 5007;

enum class Type : uint8_t {
  Hello = 0x01, HelloAck = 0x02, Auth = 0x03,
  VideoConfig = 0x10, VideoFrame = 0x11,
  AudioConfig = 0x20, AudioFrame = 0x21,
  Ping = 0x30, Pong = 0x31, Stats = 0x40,
  RequestKeyframe = 0x50, SetQuality = 0x51, Orientation = 0x52,
  Bye = 0x7F
};
enum class Codec : uint8_t { H264 = 1, HEVC = 2 };
enum class AudioCodec : uint8_t { PcmS16LE = 1 };
enum class AudioSource : uint8_t { App = 0, Mic = 1 };
enum class AuthStage : uint8_t { Challenge = 0, Response = 1, Result = 2 };

// VideoConfig frame header flags (backward compatible; default 0 = BT.709 limited range)
constexpr uint32_t kVideoFlagFullRange = 0x01;
constexpr uint32_t kVideoFlagMatrixMask = 0x06;  // bits 1..2: 0=BT.709, 1=BT.601, 2=BT.2020
constexpr uint32_t kVideoMatrixBT709 = 0x00;
constexpr uint32_t kVideoMatrixBT601 = 0x02;
constexpr uint32_t kVideoMatrixBT2020 = 0x04;

// SetQuality flags
constexpr uint8_t kQualityAppAudio = 0x01;
constexpr uint8_t kQualityMicAudio = 0x02;
constexpr uint8_t kQualityForceKey = 0x04;
constexpr uint8_t kQualityFullRange = 0x08;

// Hello capability bits stored in maxFps upper? Keep wire-compatible; extra audio cap in frame flags:
constexpr uint32_t kHelloFlagAudioCap = 0x01;
constexpr uint32_t kHelloFlagUsbTransport = 0x02;

bool isKnownType(uint8_t t);

struct Frame {
  Type type{};
  uint32_t seq = 0;
  uint32_t flags = 0;
  std::vector<uint8_t> payload;
};

std::vector<uint8_t> encodeFrame(Type type, uint32_t seq, uint32_t flags,
                                 const uint8_t* payload, size_t n);
inline std::vector<uint8_t> encodeFrame(Type t, uint32_t seq, const std::vector<uint8_t>& p, uint32_t flags = 0) {
  return encodeFrame(t, seq, flags, p.data(), p.size());
}

// Incremental, validating parser. Once it reports Error it stays in Error (caller must drop the connection).
class StreamParser {
 public:
  enum class Status { NeedMore, Frame, Error };
  void feed(const uint8_t* data, size_t n);
  Status next(Frame& out);
  const std::string& error() const { return err_; }

 private:
  Status fail(const char* m) { err_ = m; failed_ = true; return Status::Error; }
  std::vector<uint8_t> buf_;
  size_t off_ = 0;
  bool failed_ = false;
  std::string err_;
  bool seen_[256] = {};
  uint32_t last_[256] = {};
};

// ---- payloads ----
struct Hello {
  uint8_t role = 0;          // 0 = sender (phone), 1 = receiver (PC)
  uint16_t protoMin = 1, protoMax = 1;
  uint8_t codecMask = 0;     // bit0 H264, bit1 HEVC
  uint16_t maxW = 0, maxH = 0;
  uint8_t maxFps = 0;
  std::string name;          // <= 255 bytes
};
struct HelloAck {
  uint8_t version = 1;
  Codec codec = Codec::HEVC;
  uint16_t width = 0, height = 0;
  uint8_t fps = 0;
  uint32_t bitrateKbps = 0;
};
struct Auth {
  AuthStage stage = AuthStage::Challenge;
  uint8_t code = 0;                    // Challenge: 1=pin required; Result: 1=ok, 0=denied
  std::vector<uint8_t> data;           // Challenge: 32-byte nonce; Response: 32-byte HMAC-SHA256
};
struct VideoConfig {
  Codec codec = Codec::H264;
  uint16_t width = 0, height = 0;
  uint8_t fps = 0;
  uint8_t rotation = 0;      // 0..3 = 0/90/180/270 degrees
  std::vector<uint8_t> paramSets;  // Annex B SPS/PPS(/VPS)
};
struct VideoFrame {
  uint64_t capturePtsNs = 0;  // sender monotonic clock
  uint64_t sendTimeNs = 0;    // sender monotonic clock at send
  bool keyframe = false;
  std::vector<uint8_t> data;  // one access unit, Annex B
};
struct AudioConfig {
  AudioCodec codec = AudioCodec::PcmS16LE;
  uint32_t sampleRate = 48000;
  uint8_t channels = 2;
  AudioSource source = AudioSource::App;
};
struct AudioFrame {
  uint64_t capturePtsNs = 0;
  AudioSource source = AudioSource::App;
  std::vector<uint8_t> data;  // interleaved PCM S16LE
};
struct Ping { uint64_t t1 = 0; };
struct Pong { uint64_t t1 = 0, t2 = 0, t3 = 0; };
struct Stats {
  uint16_t encodeUs = 0;      // average encode time in microseconds
  uint32_t droppedFrames = 0;
  uint8_t thermalState = 0;   // 0=nominal, 1=fair, 2=serious, 3=critical
  uint8_t batteryPct = 255;   // 0..100, 255=unknown
  uint8_t charging = 0;       // 0/1
};
struct SetQuality {
  uint32_t bitrateKbps = 25000;
  uint16_t maxEdge = 0;       // 0=native, else cap longer edge
  uint8_t fps = 60;           // 30/60(/120)
  uint8_t codec = 0;          // 0=keep, 1=H264, 2=HEVC
  uint8_t flags = kQualityAppAudio;
};
struct Orientation {
  uint8_t rotation = 0;       // 0..3
  uint16_t width = 0;
  uint16_t height = 0;
};
struct Bye { uint16_t code = 0; std::string message; };

std::vector<uint8_t> encode(const Hello&);
std::vector<uint8_t> encode(const HelloAck&);
std::vector<uint8_t> encode(const Auth&);
std::vector<uint8_t> encode(const VideoConfig&);
std::vector<uint8_t> encode(const VideoFrame&);
std::vector<uint8_t> encode(const AudioConfig&);
std::vector<uint8_t> encode(const AudioFrame&);
std::vector<uint8_t> encode(const Ping&);
std::vector<uint8_t> encode(const Pong&);
std::vector<uint8_t> encode(const Stats&);
std::vector<uint8_t> encode(const SetQuality&);
std::vector<uint8_t> encode(const Orientation&);
std::vector<uint8_t> encode(const Bye&);

std::optional<Hello> decodeHello(const std::vector<uint8_t>&);
std::optional<HelloAck> decodeHelloAck(const std::vector<uint8_t>&);
std::optional<Auth> decodeAuth(const std::vector<uint8_t>&);
std::optional<VideoConfig> decodeVideoConfig(const std::vector<uint8_t>&);
std::optional<VideoFrame> decodeVideoFrame(const std::vector<uint8_t>&);
std::optional<AudioConfig> decodeAudioConfig(const std::vector<uint8_t>&);
std::optional<AudioFrame> decodeAudioFrame(const std::vector<uint8_t>&);
std::optional<Ping> decodePing(const std::vector<uint8_t>&);
std::optional<Pong> decodePong(const std::vector<uint8_t>&);
std::optional<Stats> decodeStats(const std::vector<uint8_t>&);
std::optional<SetQuality> decodeSetQuality(const std::vector<uint8_t>&);
std::optional<Orientation> decodeOrientation(const std::vector<uint8_t>&);
std::optional<Bye> decodeBye(const std::vector<uint8_t>&);

}  // namespace ss
