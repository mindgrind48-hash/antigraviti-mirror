#pragma once
#include "common.h"
#include "ss/protocol.h"

#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ssr {

using Microsoft::WRL::ComPtr;

// Shared GPU or CPU NV12 frame target owned per device session.
struct VideoSurface {
  std::mutex mu;
  ComPtr<ID3D11Texture2D> gpuNv12;        // Zero-copy D3D11VA destination (DEFAULT, NV12, SRV)
  ComPtr<ID3D11Texture2D> cpuY;           // Software fallback dynamic R8 texture
  ComPtr<ID3D11Texture2D> cpuUV;          // Software fallback dynamic R8G8 texture
  ComPtr<ID3D11ShaderResourceView> srvY;
  ComPtr<ID3D11ShaderResourceView> srvUV;
  UINT texW = 0, texH = 0;                // Actual backing texture dimensions (may be NVDEC-padded)
  int contentW = 0, contentH = 0;         // Visible video frame dimensions
  bool isGpu = false;
  bool valid = false;
  // Colorimetry (0=BT.709, 1=BT.601, 2=BT.2020)
  int colorMatrix = 0;
  bool fullRange = false;

  // CPU staging copy for SW decode fallback
  int swW = 0, swH = 0;
  std::vector<uint8_t> swY, swUV;
  bool swDirty = false;

  void reset() {
    std::lock_guard<std::mutex> lk(mu);
    srvY.Reset(); srvUV.Reset();
    gpuNv12.Reset(); cpuY.Reset(); cpuUV.Reset();
    texW = texH = 0; contentW = contentH = 0;
    isGpu = false; valid = false; swDirty = false;
  }
};

inline bool savePngWic(const std::wstring& path, const uint8_t* bgra, int w, int h, int stride) {
  if (!bgra || w <= 0 || h <= 0) return false;
  ComPtr<IWICImagingFactory> fac;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))))
    return false;
  ComPtr<IWICStream> stream;
  if (FAILED(fac->CreateStream(&stream))) return false;
  if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
  ComPtr<IWICBitmapEncoder> enc;
  if (FAILED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
  if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
  ComPtr<IWICBitmapFrameEncode> frame;
  if (FAILED(enc->CreateNewFrame(&frame, nullptr))) return false;
  if (FAILED(frame->Initialize(nullptr))) return false;
  if (FAILED(frame->SetSize(UINT(w), UINT(h)))) return false;
  WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
  if (FAILED(frame->SetPixelFormat(&pf))) return false;
  if (FAILED(frame->WritePixels(UINT(h), UINT(stride), UINT(stride) * UINT(h), const_cast<BYTE*>(bgra))))
    return false;
  if (FAILED(frame->Commit())) return false;
  return SUCCEEDED(enc->Commit());
}

inline void d3dLockFn(void* ctx) { static_cast<std::recursive_mutex*>(ctx)->lock(); }
inline void d3dUnlockFn(void* ctx) { static_cast<std::recursive_mutex*>(ctx)->unlock(); }

class Decoder {
 public:
  bool hwOn = false;
  ss::Codec codec = ss::Codec::HEVC;
  int width = 0, height = 0;

  void close() {
    if (ctx_) avcodec_free_context(&ctx_);
    if (hw_) av_buffer_unref(&hw_);
    if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
    if (shotSws_) { sws_freeContext(shotSws_); shotSws_ = nullptr; }
    if (fr_) av_frame_free(&fr_);
    if (swf_) av_frame_free(&swf_);
    if (pkt_) av_packet_free(&pkt_);
    hwOn = false;
    errs_ = 0;
  }

  ~Decoder() { close(); }

  bool open(ss::Codec c, int w, int h, bool tryHw,
            ID3D11Device* d3dDev, ID3D11DeviceContext* d3dCtx, std::recursive_mutex* d3dLock) {
    close();
    codec = c;
    width = w;
    height = h;
    dev_ = d3dDev;
    dctx_ = d3dCtx;
    dlock_ = d3dLock;

    const AVCodec* dec = avcodec_find_decoder(c == ss::Codec::H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC);
    if (!dec) return false;
    ctx_ = avcodec_alloc_context3(dec);
    if (!ctx_) return false;
    ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx_->flags2 |= AV_CODEC_FLAG2_FAST;

    if (tryHw && dev_ && dctx_ && dlock_) {
      hw_ = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
      if (hw_) {
        auto* dctx = reinterpret_cast<AVHWDeviceContext*>(hw_->data);
        auto* va = reinterpret_cast<AVD3D11VADeviceContext*>(dctx->hwctx);
        va->device = dev_;
        va->device->AddRef();
        va->device_context = dctx_;
        va->device_context->AddRef();
        va->lock = d3dLockFn;
        va->unlock = d3dUnlockFn;
        va->lock_ctx = dlock_;
        if (av_hwdevice_ctx_init(hw_) == 0) {
          ctx_->hw_device_ctx = av_buffer_ref(hw_);
          ctx_->get_format = getHwFormat;
          ctx_->thread_count = 1;
          hwOn = true;
        } else {
          av_buffer_unref(&hw_);
        }
      }
    }
    if (!hwOn) {
      ctx_->thread_count = 4;  // Fast low-latency slice decode on Ryzen 9 9900X3D
      ctx_->thread_type = FF_THREAD_SLICE;
    }
    if (avcodec_open2(ctx_, dec, nullptr) < 0) {
      if (hwOn) return open(c, w, h, false, d3dDev, d3dCtx, d3dLock);
      close();
      return false;
    }
    fr_ = av_frame_alloc();
    swf_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    return true;
  }

  void flush() {
    if (ctx_) avcodec_flush_buffers(ctx_);
  }

  // Returns true if a frame was decoded and published to `surface`.
  bool decode(const uint8_t* data, size_t size, VideoSurface& surface,
              int colorMatrix, bool fullRange,
              std::atomic<bool>& wantScreenshot, std::string& savedShotPath,
              bool& needKey, bool& requestKey) {
    if (!ctx_ || !pkt_ || !fr_ || size == 0) return false;
    if (av_new_packet(pkt_, int(size)) < 0) return false;
    memcpy(pkt_->data, data, size);
    int r = avcodec_send_packet(ctx_, pkt_);
    av_packet_unref(pkt_);
    if (r < 0) {
      if (++errs_ > 20 && hwOn) {
        open(codec, width, height, false, dev_, dctx_, dlock_);
        needKey = true;
        requestKey = true;
      }
      return false;
    }

    bool got = false;
    while (avcodec_receive_frame(ctx_, fr_) == 0) {
      errs_ = 0;
      width = fr_->width;
      height = fr_->height;

      // Save full-resolution PNG screenshot on demand (F12)
      if (wantScreenshot.exchange(false)) {
        AVFrame* sf = fr_;
        if (fr_->format == AV_PIX_FMT_D3D11) {
          av_frame_unref(swf_);
          if (av_hwframe_transfer_data(swf_, fr_, 0) == 0) sf = swf_;
          else sf = nullptr;
        }
        if (sf && sf->width > 0 && sf->height > 0) {
          shotSws_ = sws_getCachedContext(shotSws_, sf->width, sf->height, AVPixelFormat(sf->format),
                                          sf->width, sf->height, AV_PIX_FMT_BGRA, SWS_BILINEAR,
                                          nullptr, nullptr, nullptr);
          if (shotSws_) {
            std::vector<uint8_t> bgra(size_t(sf->width) * size_t(sf->height) * 4);
            uint8_t* dst[1] = {bgra.data()};
            int ds[1] = {sf->width * 4};
            sws_scale(shotSws_, sf->data, sf->linesize, 0, sf->height, dst, ds);
            std::wstring dir = knownFolder(FOLDERID_Pictures, L"ScreenShare");
            SYSTEMTIME st{};
            GetLocalTime(&st);
            wchar_t fn[96]{};
            swprintf(fn, 96, L"\\%04d%02d%02d-%02d%02d%02d.png",
                     st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            std::wstring full = dir + fn;
            if (savePngWic(full, bgra.data(), sf->width, sf->height, sf->width * 4))
              savedShotPath = wideToUtf8(full);
          }
        }
      }

      bool gpuOk = false;
      if (fr_->format == AV_PIX_FMT_D3D11 && dev_ && dctx_ && dlock_) {
        auto* srcTex = reinterpret_cast<ID3D11Texture2D*>(fr_->data[0]);
        UINT srcSlice = static_cast<UINT>(reinterpret_cast<intptr_t>(fr_->data[1]));
        if (srcTex) {
          D3D11_TEXTURE2D_DESC td{};
          srcTex->GetDesc(&td);
          if (td.Format == DXGI_FORMAT_NV12) {
            std::lock_guard<std::recursive_mutex> dl(*dlock_);
            std::lock_guard<std::mutex> sl(surface.mu);
            bool needNew = !surface.gpuNv12 || !surface.isGpu ||
                           surface.texW != td.Width || surface.texH != td.Height;
            if (needNew) {
              surface.srvY.Reset();
              surface.srvUV.Reset();
              surface.gpuNv12.Reset();
              D3D11_TEXTURE2D_DESC nd{};
              nd.Width = td.Width;
              nd.Height = td.Height;
              nd.MipLevels = 1;
              nd.ArraySize = 1;
              nd.Format = DXGI_FORMAT_NV12;
              nd.SampleDesc.Count = 1;
              nd.Usage = D3D11_USAGE_DEFAULT;
              nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
              if (SUCCEEDED(dev_->CreateTexture2D(&nd, nullptr, &surface.gpuNv12))) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                sd.Texture2D.MipLevels = 1;
                sd.Format = DXGI_FORMAT_R8_UNORM;
                HRESULT h1 = dev_->CreateShaderResourceView(surface.gpuNv12.Get(), &sd, &surface.srvY);
                sd.Format = DXGI_FORMAT_R8G8_UNORM;
                HRESULT h2 = dev_->CreateShaderResourceView(surface.gpuNv12.Get(), &sd, &surface.srvUV);
                if (SUCCEEDED(h1) && SUCCEEDED(h2)) {
                  surface.texW = td.Width;
                  surface.texH = td.Height;
                  surface.isGpu = true;
                } else {
                  surface.srvY.Reset();
                  surface.srvUV.Reset();
                  surface.gpuNv12.Reset();
                }
              }
            }
            if (surface.gpuNv12 && surface.srvY && surface.srvUV) {
              dctx_->CopySubresourceRegion(surface.gpuNv12.Get(), 0, 0, 0, 0, srcTex, srcSlice, nullptr);
              surface.contentW = fr_->width;
              surface.contentH = fr_->height;
              surface.colorMatrix = colorMatrix;
              surface.fullRange = fullRange;
              surface.valid = true;
              gpuOk = true;
              got = true;
            }
          }
        }
      }

      if (!gpuOk) {
        // Software fallback path (handles SW decode, P010 HDR, or GPUs without NV12 SRV)
        AVFrame* src = fr_;
        if (fr_->format == AV_PIX_FMT_D3D11) {
          av_frame_unref(swf_);
          if (av_hwframe_transfer_data(swf_, fr_, 0) < 0) {
            av_frame_unref(fr_);
            if (++errs_ > 20) {
              open(codec, width, height, false, dev_, dctx_, dlock_);
              needKey = true;
              requestKey = true;
              return false;
            }
            continue;
          }
          src = swf_;
        }
        int evenW = src->width & ~1;
        int evenH = src->height & ~1;
        if (evenW >= 2 && evenH >= 2) {
          std::lock_guard<std::mutex> sl(surface.mu);
          surface.swW = evenW;
          surface.swH = evenH;
          surface.swY.resize(size_t(evenW) * size_t(evenH));
          surface.swUV.resize(size_t(evenW) * size_t(evenH / 2));
          if (src->format == AV_PIX_FMT_NV12) {
            for (int y = 0; y < evenH; ++y)
              memcpy(&surface.swY[size_t(y) * size_t(evenW)], src->data[0] + size_t(y) * size_t(src->linesize[0]), size_t(evenW));
            for (int y = 0; y < evenH / 2; ++y)
              memcpy(&surface.swUV[size_t(y) * size_t(evenW)], src->data[1] + size_t(y) * size_t(src->linesize[1]), size_t(evenW));
          } else {
            sws_ = sws_getCachedContext(sws_, src->width, src->height, AVPixelFormat(src->format),
                                        evenW, evenH, AV_PIX_FMT_NV12, SWS_FAST_BILINEAR,
                                        nullptr, nullptr, nullptr);
            if (sws_) {
              uint8_t* dst[2] = {surface.swY.data(), surface.swUV.data()};
              int ds[2] = {evenW, evenW};
              sws_scale(sws_, src->data, src->linesize, 0, src->height, dst, ds);
            }
          }
          surface.contentW = evenW;
          surface.contentH = evenH;
          surface.colorMatrix = colorMatrix;
          surface.fullRange = fullRange;
          surface.isGpu = false;
          surface.swDirty = true;
          surface.valid = true;
          got = true;
        }
      }
      av_frame_unref(fr_);
    }
    return got;
  }

 private:
  static enum AVPixelFormat getHwFormat(AVCodecContext*, const enum AVPixelFormat* f) {
    for (; *f != AV_PIX_FMT_NONE; ++f) {
      if (*f == AV_PIX_FMT_D3D11) return *f;
    }
    return AV_PIX_FMT_NONE;
  }

  AVCodecContext* ctx_ = nullptr;
  AVBufferRef* hw_ = nullptr;
  SwsContext* sws_ = nullptr;
  SwsContext* shotSws_ = nullptr;
  AVFrame* fr_ = nullptr;
  AVFrame* swf_ = nullptr;
  AVPacket* pkt_ = nullptr;
  ID3D11Device* dev_ = nullptr;
  ID3D11DeviceContext* dctx_ = nullptr;
  std::recursive_mutex* dlock_ = nullptr;
  int errs_ = 0;
};

}  // namespace ssr
