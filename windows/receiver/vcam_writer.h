#pragma once
#include "common.h"
#include "../vcam/vcam_shm.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>

namespace ssr {

using Microsoft::WRL::ComPtr;

// Publishes composited BGRA frames into shared memory Local\ScreenShareVCamV2
// read by ScreenShareVCam.dll (OBS Video Capture Device, Discord, Zoom, Teams).
// Lazy: allocates zero shared memory unless enabled!
class VCamWriter {
 public:
  bool enabled = false;

  ~VCamWriter() { close(); }

  void close() {
    staging_.Reset();
    stW_ = stH_ = 0;
    if (view_) { UnmapViewOfFile(view_); view_ = nullptr; }
    if (hMap_) { CloseHandle(hMap_); hMap_ = nullptr; }
  }

  bool ensureOpen() {
    if (view_) return true;
    hMap_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                               0, DWORD(vcam::kTotalShmBytes), vcam::kShmName);
    if (!hMap_) return false;
    view_ = static_cast<uint8_t*>(MapViewOfFile(hMap_, FILE_MAP_WRITE, 0, 0, vcam::kTotalShmBytes));
    if (!view_) { CloseHandle(hMap_); hMap_ = nullptr; return false; }
    auto* hdr = reinterpret_cast<vcam::SharedHeader*>(view_);
    ZeroMemory(hdr, sizeof(*hdr));
    hdr->magic = vcam::kMagic;
    return true;
  }

  void writeFromGpu(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* srcTex, int fps) {
    if (!enabled || !dev || !ctx || !srcTex) return;
    if (!ensureOpen()) return;

    D3D11_TEXTURE2D_DESC td{};
    srcTex->GetDesc(&td);
    if (!staging_ || stW_ != td.Width || stH_ != td.Height) {
      staging_.Reset();
      D3D11_TEXTURE2D_DESC sd{};
      sd.Width = td.Width;
      sd.Height = td.Height;
      sd.MipLevels = 1;
      sd.ArraySize = 1;
      sd.Format = td.Format;
      sd.SampleDesc.Count = 1;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging_))) return;
      stW_ = td.Width;
      stH_ = td.Height;
    }

    ctx->CopyResource(staging_.Get(), srcTex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) return;

    auto* hdr = reinterpret_cast<vcam::SharedHeader*>(view_);
    uint8_t* dst = view_ + sizeof(vcam::SharedHeader);
    uint32_t outW = std::min<uint32_t>(td.Width, vcam::kMaxW);
    uint32_t outH = std::min<uint32_t>(td.Height, vcam::kMaxH);
    uint32_t dstStride = outW * 4;

    uint32_t s = hdr->seq + 1;
    hdr->seq = s | 1;  // odd = writing
    MemoryBarrier();
    for (uint32_t y = 0; y < outH; ++y) {
      memcpy(dst + size_t(y) * dstStride, static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, dstStride);
    }
    hdr->width = outW;
    hdr->height = outH;
    hdr->stride = dstStride;
    hdr->fps = uint32_t(std::clamp(fps, 15, 60));
    hdr->timestampNs = nowNs();
    MemoryBarrier();
    hdr->seq = (s | 1) + 1;  // even = ready

    ctx->Unmap(staging_.Get(), 0);
  }

  static bool isDllPresent() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring path = exe;
    size_t slash = path.find_last_of(L"\\/");
    path = (slash != std::wstring::npos ? path.substr(0, slash + 1) : L"") + L"ScreenShareVCam.dll";
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
  }

  static bool registerDll(bool install) {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    size_t slash = dir.find_last_of(L"\\/");
    dir = (slash != std::wstring::npos ? dir.substr(0, slash + 1) : L"");
    std::wstring dll = dir + L"ScreenShareVCam.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    std::wstring params = (install ? L"\"" : L"/u \"") + dll + L"\"";
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.lpVerb = L"runas";
    sei.lpFile = L"regsvr32.exe";
    sei.lpParameters = params.c_str();
    sei.nShow = SW_SHOW;
    return ShellExecuteExW(&sei) == TRUE;
  }

 private:
  HANDLE hMap_ = nullptr;
  uint8_t* view_ = nullptr;
  ComPtr<ID3D11Texture2D> staging_;
  UINT stW_ = 0, stH_ = 0;
};

}  // namespace ssr
