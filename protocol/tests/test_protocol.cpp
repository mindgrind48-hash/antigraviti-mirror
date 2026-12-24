#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "ss/protocol.h"

using namespace ss;

static int checks = 0, fails = 0;
#define CHECK(cond)                                                               \
  do {                                                                            \
    checks++;                                                                     \
    if (!(cond)) {                                                                \
      std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond);                \
      fails++;                                                                    \
    }                                                                             \
  } while (0)

static StreamParser::Status feedAll(StreamParser& p, const std::vector<uint8_t>& b, Frame& f) {
  p.feed(b.data(), b.size());
  return p.next(f);
}

int main() {
  // round trips
  Hello h; h.role = 0; h.codecMask = 3; h.maxW = 1320; h.maxH = 2868; h.maxFps = 60; h.name = "iPhone 17 Pro Max";
  auto h2 = decodeHello(encode(h)); CHECK(h2 && h2->name == "iPhone 17 Pro Max" && h2->maxW == 1320 && h2->codecMask == 3);
  HelloAck a; a.codec = Codec::HEVC; a.width = 1280; a.height = 720; a.fps = 60; a.bitrateKbps = 25000;
  auto a2 = decodeHelloAck(encode(a)); CHECK(a2 && a2->codec == Codec::HEVC && a2->bitrateKbps == 25000);
  Auth au; au.stage = AuthStage::Response; au.code = 1; au.data = {1, 2, 3, 4};
  auto au2 = decodeAuth(encode(au)); CHECK(au2 && au2->stage == AuthStage::Response && au2->code == 1 && au2->data == au.data);
  VideoConfig c; c.codec = Codec::H264; c.width = 1280; c.height = 720; c.fps = 60; c.rotation = 1; c.paramSets = {0, 0, 0, 1, 0x67, 1, 2};
  auto c2 = decodeVideoConfig(encode(c)); CHECK(c2 && c2->rotation == 1 && c2->paramSets == c.paramSets);
  VideoFrame v; v.capturePtsNs = 0x0102030405060708ull; v.sendTimeNs = 99; v.keyframe = true; v.data = {1, 2, 3};
  auto v2 = decodeVideoFrame(encode(v)); CHECK(v2 && v2->capturePtsNs == v.capturePtsNs && v2->keyframe && v2->data == v.data);
  AudioConfig ac; ac.codec = AudioCodec::PcmS16LE; ac.sampleRate = 48000; ac.channels = 2; ac.source = AudioSource::App;
  auto ac2 = decodeAudioConfig(encode(ac)); CHECK(ac2 && ac2->sampleRate == 48000 && ac2->channels == 2 && ac2->source == AudioSource::App);
  AudioFrame af; af.capturePtsNs = 12345; af.source = AudioSource::Mic; af.data = {0, 1, 2, 3};
  auto af2 = decodeAudioFrame(encode(af)); CHECK(af2 && af2->capturePtsNs == 12345 && af2->source == AudioSource::Mic && af2->data == af.data);
  Stats st; st.encodeUs = 2400; st.droppedFrames = 3; st.thermalState = 1; st.batteryPct = 87; st.charging = 1;
  auto st2 = decodeStats(encode(st)); CHECK(st2 && st2->encodeUs == 2400 && st2->droppedFrames == 3 && st2->thermalState == 1 && st2->batteryPct == 87 && st2->charging == 1);
  SetQuality sq; sq.bitrateKbps = 35000; sq.maxEdge = 1920; sq.fps = 60; sq.codec = 2; sq.flags = kQualityAppAudio | kQualityMicAudio;
  auto sq2 = decodeSetQuality(encode(sq)); CHECK(sq2 && sq2->bitrateKbps == 35000 && sq2->maxEdge == 1920 && sq2->fps == 60 && sq2->codec == 2 && sq2->flags == sq.flags);
  Orientation ori; ori.rotation = 3; ori.width = 2868; ori.height = 1320;
  auto ori2 = decodeOrientation(encode(ori)); CHECK(ori2 && ori2->rotation == 3 && ori2->width == 2868 && ori2->height == 1320);
  auto pg = decodePing(encode(Ping{42})); CHECK(pg && pg->t1 == 42);
  auto po = decodePong(encode(Pong{1, 2, 3})); CHECK(po && po->t3 == 3);
  auto by = decodeBye(encode(Bye{7, "x"})); CHECK(by && by->code == 7 && by->message == "x");

  // malformed payloads rejected
  CHECK(!decodeHello({}));
  CHECK(!decodeHelloAck({1, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0}));            // invalid codec
  CHECK(!decodeAuth({9, 0, 0, 0}));                                       // invalid stage
  CHECK(!decodeVideoConfig(encode(VideoConfig{Codec::H264, 0, 720, 60, 0, {}})));  // zero width
  { auto b = encode(c); b.pop_back(); CHECK(!decodeVideoConfig(b)); }    // truncated
  { auto b = encode(c); b.push_back(0); CHECK(!decodeVideoConfig(b)); }  // trailing junk
  CHECK(!decodeVideoFrame(std::vector<uint8_t>(17, 0)));                 // empty frame data
  CHECK(!decodeAudioConfig(encode(AudioConfig{AudioCodec::PcmS16LE, 100, 2, AudioSource::App})));  // bad sample rate
  CHECK(!decodeAudioConfig(encode(AudioConfig{AudioCodec::PcmS16LE, 48000, 5, AudioSource::App}))); // bad channels
  CHECK(!decodeAudioFrame(std::vector<uint8_t>(10, 0)));                 // odd PCM byte count
  CHECK(!decodeStats({0, 0, 0, 0, 0, 0, 9, 50, 0}));                     // bad thermal state
  CHECK(!decodeSetQuality(encode(SetQuality{10, 0, 60, 2, 0})));         // bitrate too low
  CHECK(!decodeSetQuality(encode(SetQuality{20000, 0, 60, 9, 0})));      // bad codec
  CHECK(!decodeOrientation({5, 0, 0, 0, 0}));                            // bad rotation
  CHECK(!decodePing({1, 2}));

  // parser: byte-by-byte feeding, several frames with flags
  {
    StreamParser p; Frame f;
    auto b1 = encodeFrame(Type::Ping, 0, 0x05, encode(Ping{1}).data(), 8);
    auto b2 = encodeFrame(Type::Ping, 1, 0x00, encode(Ping{2}).data(), 8);
    std::vector<uint8_t> all = b1; all.insert(all.end(), b2.begin(), b2.end());
    int got = 0; uint32_t firstFlags = 0;
    for (uint8_t x : all) {
      p.feed(&x, 1);
      while (p.next(f) == StreamParser::Status::Frame) {
        if (got == 0) firstFlags = f.flags;
        got++;
      }
    }
    CHECK(got == 2 && firstFlags == 0x05);
  }
  // parser: errors
  { StreamParser p; Frame f; auto b = encodeFrame(Type::Ping, 0, 0, nullptr, 0); b[0] = 0; CHECK(feedAll(p, b, f) == StreamParser::Status::Error); CHECK(p.next(f) == StreamParser::Status::Error); }
  { StreamParser p; Frame f; auto b = encodeFrame(Type::Ping, 0, 0, nullptr, 0); b[2] = 2; CHECK(feedAll(p, b, f) == StreamParser::Status::Error); }
  { StreamParser p; Frame f; auto b = encodeFrame(Type::Ping, 0, 0, nullptr, 0); b[3] = 0x99; CHECK(feedAll(p, b, f) == StreamParser::Status::Error); }
  { StreamParser p; Frame f; auto b = encodeFrame(Type::Ping, 0, 0, nullptr, 0); b[4] = 0xFF; CHECK(feedAll(p, b, f) == StreamParser::Status::Error); }  // 4 GiB length
  { StreamParser p; Frame f; auto b = encodeFrame(Type::Ping, 5, 0, nullptr, 0); CHECK(feedAll(p, b, f) == StreamParser::Status::Frame);
    auto r = encodeFrame(Type::Ping, 4, 0, nullptr, 0); CHECK(feedAll(p, r, f) == StreamParser::Status::Error); }  // seq regression
  { StreamParser p; Frame f; auto b = encodeFrame(Type::Ping, 0, 0, nullptr, 0); CHECK(feedAll(p, b, f) == StreamParser::Status::Frame);
    auto r = encodeFrame(Type::Ping, 0, 0, nullptr, 0); CHECK(feedAll(p, r, f) == StreamParser::Status::Error); }  // duplicate seq
  { StreamParser p; Frame f; auto b = encodeFrame(Type::Ping, 0, 0, nullptr, 0); CHECK(feedAll(p, b, f) == StreamParser::Status::Frame);
    auto r = encodeFrame(Type::Ping, 0x7FFFFFFF, 0, nullptr, 0); CHECK(feedAll(p, r, f) == StreamParser::Status::Error); }  // huge jump
  { StreamParser p; Frame f; auto b = encodeFrame(Type::VideoFrame, 0, 0, std::vector<uint8_t>(100, 7).data(), 100); b.resize(60);
    CHECK(feedAll(p, b, f) == StreamParser::Status::NeedMore); }  // truncated payload waits, no error

  // fuzz: random bytes and random mutations of valid streams must never crash / hang
  std::mt19937 rng(12345);
  for (int it = 0; it < 20000; it++) {
    StreamParser p; Frame f;
    std::vector<uint8_t> b(rng() % 300);
    for (auto& x : b) x = uint8_t(rng());
    p.feed(b.data(), b.size());
    int guard = 0;
    while (p.next(f) == StreamParser::Status::Frame && ++guard < 1000) {}
  }
  for (int it = 0; it < 20000; it++) {
    StreamParser p; Frame f;
    VideoFrame vf; vf.data.assign(1 + rng() % 50, 1); vf.keyframe = rng() & 1;
    auto ev = encode(vf);
    auto b = encodeFrame(Type::VideoFrame, 0, 0, ev.data(), ev.size());
    for (int m = 0; m < 3; m++) b[rng() % b.size()] ^= uint8_t(1u << (rng() % 8));
    p.feed(b.data(), b.size());
    if (p.next(f) == StreamParser::Status::Frame) (void)decodeVideoFrame(f.payload);
  }

  std::printf("%d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}
