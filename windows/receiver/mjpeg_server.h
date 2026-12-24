#pragma once
#include "common.h"
#include "ss/protocol.h"

#include <wincodec.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ssr {

using Microsoft::WRL::ComPtr;

// Ultra-lightweight local HTTP MJPEG server (http://127.0.0.1:5008/stream).
// Uses Windows 11 built-in WIC JPEG encoder (zero extra DLLs).
// Works inside OBS Browser Source, Media Source, and VLC as an extra OBS import option.
class MjpegServer {
 public:
  std::atomic<bool> running{false};

  ~MjpegServer() { stop(); }

  void start() {
    if (running.exchange(true)) return;
    thread_ = std::thread([this] { serve(); });
  }

  void stop() {
    if (!running.exchange(false)) return;
    if (listenSock_ != INVALID_SOCKET) { closesocket(listenSock_); listenSock_ = INVALID_SOCKET; }
    if (thread_.joinable()) thread_.join();
  }

  void submitBgra(const uint8_t* bgra, int w, int h, int stride) {
    if (!running || !bgra || w <= 0 || h <= 0) return;
    uint64_t t = nowNs();
    if (t - lastEncodeNs_ < 30000000ull) return;  // cap ~33 fps to save CPU for MJPEG fallback
    lastEncodeNs_ = t;

    std::vector<uint8_t> jpg;
    if (!encodeJpeg(bgra, w, h, stride, jpg) || jpg.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    latestJpeg_ = std::move(jpg);
    seq_++;
  }

 private:
  static bool encodeJpeg(const uint8_t* bgra, int w, int h, int stride, std::vector<uint8_t>& out) {
    ComPtr<IWICImagingFactory> fac;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))))
      return false;
    ComPtr<IStream> memStream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &memStream))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(fac->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(memStream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(enc->CreateNewFrame(&frame, &props))) return false;
    if (props) {
      PROPBAG2 opt{};
      opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
      VARIANT v{}; VariantInit(&v); v.vt = VT_R4; v.fltVal = 0.85f;
      props->Write(1, &opt, &v);
    }
    if (FAILED(frame->Initialize(props.Get()))) return false;
    if (FAILED(frame->SetSize(UINT(w), UINT(h)))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pf))) return false;
    if (FAILED(frame->WritePixels(UINT(h), UINT(stride), UINT(stride) * UINT(h), const_cast<BYTE*>(bgra))))
      return false;
    if (FAILED(frame->Commit()) || FAILED(enc->Commit())) return false;

    STATSTG st{};
    if (FAILED(memStream->Stat(&st, STATFLAG_NONAME))) return false;
    size_t sz = size_t(st.cbSize.QuadPart);
    out.resize(sz);
    LARGE_INTEGER z{};
    memStream->Seek(z, STREAM_SEEK_SET, nullptr);
    ULONG read = 0;
    memStream->Read(out.data(), ULONG(sz), &read);
    out.resize(read);
    return read > 0;
  }

  void serve() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
    if (l == INVALID_SOCKET) { running = false; CoUninitialize(); return; }
    listenSock_ = l;
    int one = 1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(ss::kDefaultMjpegPort);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (bind(l, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(l, 4) != 0) {
      closesocket(l);
      listenSock_ = INVALID_SOCKET;
      running = false;
      CoUninitialize();
      return;
    }
    while (running) {
      fd_set f; FD_ZERO(&f); FD_SET(l, &f);
      timeval tv{0, 200000};
      if (select(0, &f, nullptr, nullptr, &tv) <= 0) continue;
      SOCKET c = accept(l, nullptr, nullptr);
      if (c == INVALID_SOCKET) continue;
      std::thread([this, c] {
        char req[1024]{};
        recv(c, req, sizeof(req) - 1, 0);
        const char* hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: multipart/x-mixed-replace; boundary=ssframe\r\n"
            "Cache-Control: no-cache\r\nConnection: close\r\n\r\n";
        send(c, hdr, int(strlen(hdr)), 0);
        uint64_t last = 0;
        while (running) {
          std::vector<uint8_t> jpg;
          uint64_t cur = 0;
          {
            std::lock_guard<std::mutex> lk(mu_);
            if (seq_ != last && !latestJpeg_.empty()) { jpg = latestJpeg_; cur = seq_; }
          }
          if (!jpg.empty()) {
            last = cur;
            char part[160]{};
            int plen = snprintf(part, sizeof(part),
                                "--ssframe\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n", jpg.size());
            if (send(c, part, plen, 0) <= 0) break;
            if (send(c, reinterpret_cast<const char*>(jpg.data()), int(jpg.size()), 0) <= 0) break;
            if (send(c, "\r\n", 2, 0) <= 0) break;
          } else {
            Sleep(15);
          }
        }
        closesocket(c);
      }).detach();
    }
    if (listenSock_ != INVALID_SOCKET) { closesocket(listenSock_); listenSock_ = INVALID_SOCKET; }
    CoUninitialize();
  }

  std::thread thread_;
  SOCKET listenSock_ = INVALID_SOCKET;
  std::mutex mu_;
  std::vector<uint8_t> latestJpeg_;
  uint64_t seq_ = 0;
  std::atomic<uint64_t> lastEncodeNs_{0};
};

}  // namespace ssr
