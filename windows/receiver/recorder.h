#pragma once
#include "common.h"
#include "ss/protocol.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
}

#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ssr {

// Crash-safe zero-reencode MKV recorder (stream-copy H.264/HEVC + PCM S16LE audio).
// Plays directly in OBS, VLC, DaVinci Resolve, Premiere.
class MkvRecorder {
 public:
  ~MkvRecorder() { close(); }

  bool isOpen() const { return fmt_ != nullptr; }

  bool open(ss::Codec codec, int w, int h, int fps, const std::vector<uint8_t>& paramSets, bool withAudio) {
    std::lock_guard<std::mutex> lk(mu_);
    closeUnlocked();
    std::wstring dir = knownFolder(FOLDERID_Videos, L"ScreenShare");
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[96]{};
    swprintf(name, 96, L"\\%04d%02d%02d-%02d%02d%02d.mkv",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::string path = wideToUtf8(dir + name);

    if (avformat_alloc_output_context2(&fmt_, nullptr, "matroska", path.c_str()) < 0 || !fmt_) {
      closeUnlocked();
      return false;
    }

    vs_ = avformat_new_stream(fmt_, nullptr);
    if (!vs_) { closeUnlocked(); return false; }
    vs_->id = 0;
    vs_->time_base = {1, 90000};
    AVCodecParameters* vp = vs_->codecpar;
    vp->codec_type = AVMEDIA_TYPE_VIDEO;
    vp->codec_id = (codec == ss::Codec::HEVC) ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    vp->width = w;
    vp->height = h;
    vs_->avg_frame_rate = {std::max(1, fps), 1};
    if (!paramSets.empty()) {
      vp->extradata = static_cast<uint8_t*>(av_mallocz(paramSets.size() + AV_INPUT_BUFFER_PADDING_SIZE));
      if (vp->extradata) {
        memcpy(vp->extradata, paramSets.data(), paramSets.size());
        vp->extradata_size = int(paramSets.size());
      }
    }

    if (withAudio) {
      as_ = avformat_new_stream(fmt_, nullptr);
      if (as_) {
        as_->id = 1;
        as_->time_base = {1, 48000};
        AVCodecParameters* ap = as_->codecpar;
        ap->codec_type = AVMEDIA_TYPE_AUDIO;
        ap->codec_id = AV_CODEC_ID_PCM_S16LE;
        ap->sample_rate = 48000;
        av_channel_layout_default(&ap->ch_layout, 2);
      }
    }

    if (!(fmt_->oformat->flags & AVFMT_NOFILE)) {
      if (avio_open(&fmt_->pb, path.c_str(), AVIO_FLAG_WRITE) < 0) {
        closeUnlocked();
        return false;
      }
    }
    if (avformat_write_header(fmt_, nullptr) < 0) {
      closeUnlocked();
      return false;
    }
    waitKey_ = true;
    t0Ns_ = 0;
    lastVPts_ = -1;
    lastAPts_ = -1;
    path_ = path;
    return true;
  }

  void writeVideo(const uint8_t* data, size_t size, bool keyframe, uint64_t ptsNs) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!fmt_ || !vs_ || !data || !size) return;
    if (waitKey_) {
      if (!keyframe) return;
      waitKey_ = false;
      t0Ns_ = ptsNs;
    }
    int64_t relNs = (ptsNs >= t0Ns_) ? int64_t(ptsNs - t0Ns_) : 0;
    int64_t pts = av_rescale_q(relNs, {1, 1000000000}, vs_->time_base);
    if (pts <= lastVPts_) pts = lastVPts_ + 1;
    lastVPts_ = pts;

    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return;
    if (av_new_packet(pkt, int(size)) == 0) {
      memcpy(pkt->data, data, size);
      pkt->stream_index = vs_->index;
      pkt->pts = pkt->dts = pts;
      pkt->flags = keyframe ? AV_PKT_FLAG_KEY : 0;
      av_interleaved_write_frame(fmt_, pkt);
    }
    av_packet_free(&pkt);
  }

  void writeAudio(const uint8_t* data, size_t size, uint64_t ptsNs) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!fmt_ || !as_ || waitKey_ || !data || !size) return;
    int64_t relNs = (ptsNs >= t0Ns_) ? int64_t(ptsNs - t0Ns_) : 0;
    int64_t pts = av_rescale_q(relNs, {1, 1000000000}, as_->time_base);
    if (pts <= lastAPts_) pts = lastAPts_ + 1;
    lastAPts_ = pts;

    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return;
    if (av_new_packet(pkt, int(size)) == 0) {
      memcpy(pkt->data, data, size);
      pkt->stream_index = as_->index;
      pkt->pts = pkt->dts = pts;
      av_interleaved_write_frame(fmt_, pkt);
    }
    av_packet_free(&pkt);
  }

  void close() {
    std::lock_guard<std::mutex> lk(mu_);
    closeUnlocked();
  }

  std::string lastPath() const {
    std::lock_guard<std::mutex> lk(mu_);
    return path_;
  }

 private:
  void closeUnlocked() {
    if (!fmt_) return;
    if (fmt_->pb) {
      av_write_trailer(fmt_);
      if (!(fmt_->oformat->flags & AVFMT_NOFILE)) avio_closep(&fmt_->pb);
    }
    avformat_free_context(fmt_);
    fmt_ = nullptr;
    vs_ = nullptr;
    as_ = nullptr;
    waitKey_ = true;
  }

  mutable std::mutex mu_;
  AVFormatContext* fmt_ = nullptr;
  AVStream* vs_ = nullptr;
  AVStream* as_ = nullptr;
  bool waitKey_ = true;
  uint64_t t0Ns_ = 0;
  int64_t lastVPts_ = -1;
  int64_t lastAPts_ = -1;
  std::string path_;
};

}  // namespace ssr
