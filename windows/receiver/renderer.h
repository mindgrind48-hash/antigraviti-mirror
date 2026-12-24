#pragma once
#include "decoder.h"
#include "spout_out.h"
#include "vcam_writer.h"
#include "mjpeg_server.h"

#include <d3dcompiler.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

namespace ssr {

// ScreenShare Pro v2.0 Renderer:
//   - Fixes 180-degree landscape upside-down bug (rot 1 & 3 swapped to match CGImagePropertyOrientation!)
//   - Adds live CAS-style sharpening filter (Off / Subtle / Crisp)
//   - Adds custom background / Chroma Key Green / Magenta + Reflector-style rounded bezel border
//   - Renders to an offscreen composited BGRA GPU texture that simultaneously feeds:
//       1) Window swapchain (OBS WGC-safe Flip without tearing by default, OR BitBlt-Safe GDI, OR Tearing)
//       2) Spout2 zero-copy VRAM texture sender ("ScreenShare Pro")
//       3) DirectShow Virtual Camera ("ScreenShare Virtual Camera") via lazy shared memory
//       4) Local HTTP MJPEG preview server (http://127.0.0.1:5008/stream)
static const char* kHlslShader = R"(
cbuffer CB : register(b0) {
  int rot;
  int flipH;
  int fullRange;
  int matrixId;       // 0=BT.709, 1=BT.601, 2=BT.2020
  float2 uvScale;     // visible / backing texture dimensions (crops NVDEC padding)
  float sharpenAmt;   // 0.0=off, 0.35=subtle, 0.75=crisp
  int bezelOn;        // 1=subtle rounded phone border
};
Texture2D ty : register(t0);
Texture2D tuv : register(t1);
SamplerState ss : register(s0);

struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; };
VO vs(uint id : SV_VertexID) {
  VO o;
  float2 t = float2((id << 1) & 2, id & 2);
  o.uv = t;
  o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
  return o;
}

float2 mapUv(float2 u) {
  if (flipH != 0) u.x = 1.0 - u.x;
  float2 s = u;
  // FIXED mapping for ReplayKit CGImagePropertyOrientation (rot 1 & 3 swapped vs v1.0!)
  if (rot == 1)      s = float2(1.0 - u.y, u.x);
  else if (rot == 2) s = float2(1.0 - u.x, 1.0 - u.y);
  else if (rot == 3) s = float2(u.y, 1.0 - u.x);
  s = clamp(s, float2(0.0, 0.0), float2(1.0, 1.0)) * uvScale;
  return min(s, uvScale - float2(0.0005, 0.0005));
}

float3 yuvToRgb(float y, float2 c) {
  if (fullRange != 0) {
    c -= float2(128.0 / 255.0, 128.0 / 255.0);
  } else {
    y = (y - 16.0 / 255.0) * (255.0 / 219.0);
    c = (c - 128.0 / 255.0) * (255.0 / 224.0);
  }
  if (matrixId == 1) {
    return saturate(float3(y + 1.4020 * c.y, y - 0.344136 * c.x - 0.714136 * c.y, y + 1.7720 * c.x));
  } else if (matrixId == 2) {
    return saturate(float3(y + 1.4746 * c.y, y - 0.16455 * c.x - 0.57135 * c.y, y + 1.8814 * c.x));
  }
  return saturate(float3(y + 1.5748 * c.y, y - 0.1873 * c.x - 0.4681 * c.y, y + 1.8556 * c.x));
}

float4 ps(VO i) : SV_Target {
  float2 s = mapUv(i.uv);
  float y = ty.Sample(ss, s).r;
  float2 c = tuv.Sample(ss, s).rg;

  // Lightweight luma sharpening (CAS-style unsharp mask in Y channel — crisp text & HUD in OBS!)
  if (sharpenAmt > 0.01) {
    uint tw, th;
    ty.GetDimensions(tw, th);
    float2 px = float2(1.0 / max(tw, 1), 1.0 / max(th, 1));
    float yL = ty.Sample(ss, clamp(s - float2(px.x, 0), float2(0,0), uvScale)).r;
    float yR = ty.Sample(ss, clamp(s + float2(px.x, 0), float2(0,0), uvScale)).r;
    float yU = ty.Sample(ss, clamp(s - float2(0, px.y), float2(0,0), uvScale)).r;
    float yD = ty.Sample(ss, clamp(s + float2(0, px.y), float2(0,0), uvScale)).r;
    float blur = 0.25 * (yL + yR + yU + yD);
    y = saturate(y + (y - blur) * sharpenAmt);
  }

  float3 rgb = yuvToRgb(y, c);

  if (bezelOn != 0) {
    float2 q = abs(i.uv - 0.5) - float2(0.47, 0.47);
    float d = length(max(q, 0.0)) - 0.03;
    if (d > 0.0) discard;
    if (d > -0.008) rgb = lerp(rgb, float3(0.28, 0.30, 0.36), 0.85);
  }
  return float4(rgb, 1.0);
}
)";

static const char* kBlitPs = R"(
Texture2D tSrc : register(t0);
SamplerState ss : register(s0);
struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; };
float4 psBlit(VO i) : SV_Target { return tSrc.Sample(ss, i.uv); }
)";

struct alignas(16) ShaderCB {
  int rot = 0;
  int flipH = 0;
  int fullRange = 0;
  int matrixId = 0;
  float uvScaleX = 1.0f;
  float uvScaleY = 1.0f;
  float sharpenAmt = 0.35f;
  int bezelOn = 0;
};

struct RenderTile {
  VideoSurface* surface = nullptr;
  int streamRot = 0;       // 0..3 from ReplayKit
  bool focused = false;
  RECT rect{};
};

inline int resolveRotation(int streamRot, int rotMode) {
  switch (rotMode) {
    case 1: return (streamRot & 1) ? ((streamRot + 2) & 3) : streamRot;  // Invert landscape 180°
    case 2: return 0;
    case 3: return 1;
    case 4: return 2;
    case 5: return 3;
    default: return streamRot & 3;
  }
}

class Renderer {
 public:
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  std::recursive_mutex d3dLock;
  bool tearingSupported = false;

  SpoutOut spout;
  VCamWriter vcam;
  MjpegServer mjpeg;

  int bw = 1, bh = 1;
  int scaleMode = 0;
  int rotMode = 0;         // 0=Auto(Fixed), 1=InvertLandscape180, 2=0, 3=90, 4=180, 5=270
  bool flipH = false;
  int colorMode = 0;
  int sharpen = 1;         // 0=Off, 1=Subtle, 2=Crisp
  int bgMode = 0;          // 0=Dark, 1=Black, 2=ChromaGreen, 3=ChromaMagenta
  bool bezelFrame = false;
  int obsCompatMode = 0;   // 0=D3D11 Flip (no tearing), 1=BitBlt-Safe GDI, 2=Tearing
  float zoom = 1.0f;
  float panX = 0.0f, panY = 0.0f;

  bool init(HWND hwnd, int compatMode) {
    hwnd_ = hwnd;
    obsCompatMode = compatMode;
    UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL flOut{};
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   levels, 2, D3D11_SDK_VERSION, &dev, &flOut, &ctx);
    if (FAILED(hr)) {
      hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                             nullptr, 0, D3D11_SDK_VERSION, &dev, &flOut, &ctx);
      if (FAILED(hr)) return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice> dd; dev.As(&dd);
    ComPtr<IDXGIAdapter> ad; dd->GetAdapter(&ad);
    ComPtr<IDXGIFactory2> fac2; ad->GetParent(IID_PPV_ARGS(&fac2));
    ComPtr<IDXGIFactory5> fac5;
    if (SUCCEEDED(fac2.As(&fac5))) {
      BOOL allow = FALSE;
      if (SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
        tearingSupported = (allow == TRUE);
    }

    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    d.Scaling = DXGI_SCALING_NONE;
    if (tearingSupported) d.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    RECT rc{};
    GetClientRect(hwnd, &rc);
    d.Width = UINT(std::max<LONG>(rc.right, 1));
    d.Height = UINT(std::max<LONG>(rc.bottom, 1));
    if (FAILED(fac2->CreateSwapChainForHwnd(dev.Get(), hwnd, &d, nullptr, nullptr, &sc_))) return false;
    fac2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    ComPtr<ID3DBlob> vb, pb, bb, err;
    if (FAILED(D3DCompile(kHlslShader, strlen(kHlslShader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vb, &err)))
      return false;
    if (FAILED(D3DCompile(kHlslShader, strlen(kHlslShader), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &pb, &err)))
      return false;
    if (FAILED(D3DCompile(kBlitPs, strlen(kBlitPs), nullptr, nullptr, nullptr, "psBlit", "ps_5_0", 0, 0, &bb, &err)))
      return false;
    dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs_);
    dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps_);
    dev->CreatePixelShader(bb->GetBufferPointer(), bb->GetBufferSize(), nullptr, &psBlit_);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    dev->CreateSamplerState(&sd, &smp_);

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(ShaderCB);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    dev->CreateBuffer(&bd, nullptr, &cb_);

    spout.init(dev.Get());
    return resize(int(d.Width), int(d.Height));
  }

  bool resize(int w, int h) {
    if (!sc_ || w <= 0 || h <= 0) return true;
    std::lock_guard<std::recursive_mutex> dl(d3dLock);
    rtv_.Reset();
    compRtv_.Reset();
    compSrv_.Reset();
    compTex_.Reset();
    gdiStage_.Reset();
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    UINT fl = tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    if (FAILED(sc_->ResizeBuffers(0, UINT(w), UINT(h), DXGI_FORMAT_UNKNOWN, fl))) return false;
    ComPtr<ID3D11Texture2D> bb;
    sc_->GetBuffer(0, IID_PPV_ARGS(&bb));
    if (FAILED(dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv_))) return false;

    // Offscreen composited BGRA render target (feeds Spout2, VCam, BitBlt GDI, MJPEG, and SwapChain)
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &compTex_))) {
      dev->CreateRenderTargetView(compTex_.Get(), nullptr, &compRtv_);
      dev->CreateShaderResourceView(compTex_.Get(), nullptr, &compSrv_);
    }

    bw = w;
    bh = h;
    return true;
  }

  void draw(std::vector<RenderTile>& tiles, int streamFps = 60) {
    if (!rtv_ || !compRtv_ || !compTex_) return;
    std::lock_guard<std::recursive_mutex> dl(d3dLock);

    float clear[4] = {0.04f, 0.04f, 0.055f, 1.0f};
    if (bgMode == 1) { clear[0] = 0.0f; clear[1] = 0.0f; clear[2] = 0.0f; }
    else if (bgMode == 2) { clear[0] = 0.0f; clear[1] = 1.0f; clear[2] = 0.0f; }
    else if (bgMode == 3) { clear[0] = 1.0f; clear[1] = 0.0f; clear[2] = 1.0f; }

    ctx->OMSetRenderTargets(1, compRtv_.GetAddressOf(), nullptr);
    ctx->ClearRenderTargetView(compRtv_.Get(), clear);

    const size_t n = tiles.size();
    if (n > 0) {
      int cols = (n == 1) ? 1 : 2;
      int rows = (n <= 2) ? 1 : 2;
      int cellW = std::max(1, bw / cols);
      int cellH = std::max(1, bh / rows);
      int gap = (n > 1) ? 4 : 0;

      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->IASetInputLayout(nullptr);
      ctx->VSSetShader(vs_.Get(), nullptr, 0);
      ctx->PSSetShader(ps_.Get(), nullptr, 0);
      ctx->PSSetConstantBuffers(0, 1, cb_.GetAddressOf());
      ctx->PSSetSamplers(0, 1, smp_.GetAddressOf());

      for (size_t i = 0; i < n && i < 4; ++i) {
        int col = int(i) % cols;
        int row = int(i) / cols;
        int cx = col * cellW + gap / 2;
        int cy = row * cellH + gap / 2;
        int cw = std::max(1, cellW - gap);
        int ch = std::max(1, cellH - gap);
        tiles[i].rect = {cx, cy, cx + cw, cy + ch};

        VideoSurface* surf = tiles[i].surface;
        if (!surf) continue;
        std::lock_guard<std::mutex> sl(surf->mu);
        if (!surf->valid) continue;

        if (!surf->isGpu && surf->swDirty && surf->swW >= 2 && surf->swH >= 2) {
          if (surf->texW != UINT(surf->swW) || surf->texH != UINT(surf->swH) || !surf->cpuY) {
            surf->srvY.Reset(); surf->srvUV.Reset();
            surf->cpuY.Reset(); surf->cpuUV.Reset();
            D3D11_TEXTURE2D_DESC d{};
            d.Width = UINT(surf->swW); d.Height = UINT(surf->swH);
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DYNAMIC;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            dev->CreateTexture2D(&d, nullptr, &surf->cpuY);
            d.Width = UINT(surf->swW / 2); d.Height = UINT(surf->swH / 2);
            d.Format = DXGI_FORMAT_R8G8_UNORM;
            dev->CreateTexture2D(&d, nullptr, &surf->cpuUV);
            if (surf->cpuY) dev->CreateShaderResourceView(surf->cpuY.Get(), nullptr, &surf->srvY);
            if (surf->cpuUV) dev->CreateShaderResourceView(surf->cpuUV.Get(), nullptr, &surf->srvUV);
            surf->texW = UINT(surf->swW);
            surf->texH = UINT(surf->swH);
          }
          D3D11_MAPPED_SUBRESOURCE m{};
          if (surf->cpuY && SUCCEEDED(ctx->Map(surf->cpuY.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            for (int y = 0; y < surf->swH; ++y)
              memcpy(static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch,
                     &surf->swY[size_t(y) * size_t(surf->swW)], size_t(surf->swW));
            ctx->Unmap(surf->cpuY.Get(), 0);
          }
          if (surf->cpuUV && SUCCEEDED(ctx->Map(surf->cpuUV.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            for (int y = 0; y < surf->swH / 2; ++y)
              memcpy(static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch,
                     &surf->swUV[size_t(y) * size_t(surf->swW)], size_t(surf->swW));
            ctx->Unmap(surf->cpuUV.Get(), 0);
          }
          surf->swDirty = false;
        }
        if (!surf->srvY || !surf->srvUV || surf->texW == 0 || surf->texH == 0) continue;

        int rot = resolveRotation(tiles[i].streamRot, rotMode);
        float iw = float((rot & 1) ? surf->contentH : surf->contentW);
        float ih = float((rot & 1) ? surf->contentW : surf->contentH);
        if (iw < 1.0f || ih < 1.0f) continue;

        float W = float(cw), H = float(ch), vw = W, vh = H;
        if (scaleMode == 1) { vw = W; vh = H; }
        else {
          float s = (scaleMode == 0) ? std::min(W / iw, H / ih)
                  : (scaleMode == 2) ? std::max(W / iw, H / ih)
                                     : 1.0f;
          vw = iw * s;
          vh = ih * s;
        }
        float z = (n == 1) ? zoom : 1.0f;
        float px = (n == 1) ? panX : 0.0f;
        float py = (n == 1) ? panY : 0.0f;
        vw *= z; vh *= z;

        D3D11_VIEWPORT vp{float(cx) + (W - vw) * 0.5f + px, float(cy) + (H - vh) * 0.5f + py, vw, vh, 0.0f, 1.0f};
        ctx->RSSetViewports(1, &vp);
        D3D11_RECT sr{cx, cy, cx + cw, cy + ch};
        ctx->RSSetScissorRects(1, &sr);

        ShaderCB cb{};
        cb.rot = rot;
        cb.flipH = flipH ? 1 : 0;
        cb.fullRange = (colorMode == 1) ? 1 : (colorMode == 2) ? 0 : (surf->fullRange ? 1 : 0);
        cb.matrixId = surf->colorMatrix;
        cb.uvScaleX = std::clamp(float(surf->contentW) / float(surf->texW), 0.01f, 1.0f);
        cb.uvScaleY = std::clamp(float(surf->contentH) / float(surf->texH), 0.01f, 1.0f);
        cb.sharpenAmt = (sharpen == 1) ? 0.35f : (sharpen == 2) ? 0.75f : 0.0f;
        cb.bezelOn = bezelFrame ? 1 : 0;
        ctx->UpdateSubresource(cb_.Get(), 0, nullptr, &cb, 0, 0);

        ID3D11ShaderResourceView* srvs[2] = {surf->srvY.Get(), surf->srvUV.Get()};
        ctx->PSSetShaderResources(0, 2, srvs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nulls[2] = {nullptr, nullptr};
        ctx->PSSetShaderResources(0, 2, nulls);
      }
    }

    // 1) Spout2 zero-copy VRAM output (0% CPU, <0.05 ms!)
    spout.send(compTex_.Get());

    // 2) Virtual Camera shared memory (only read back when enabled!)
    if (vcam.enabled) vcam.writeFromGpu(dev.Get(), ctx.Get(), compTex_.Get(), streamFps);

    // 3) CPU readback shared between BitBlt-Safe GDI mode & HTTP MJPEG server
    bool needCpu = (obsCompatMode == 1) || mjpeg.running.load();
    if (needCpu && hwnd_) {
      if (!gdiStage_ || stW_ != bw || stH_ != bh) {
        gdiStage_.Reset();
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = UINT(bw); sd.Height = UINT(bh);
        sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &gdiStage_))) {
          stW_ = bw; stH_ = bh;
        }
      }
      if (gdiStage_) {
        ctx->CopyResource(gdiStage_.Get(), compTex_.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(gdiStage_.Get(), 0, D3D11_MAP_READ, 0, &m))) {
          if (mjpeg.running.load()) {
            mjpeg.submitBgra(static_cast<const uint8_t*>(m.pData), bw, bh, int(m.RowPitch));
          }
          if (obsCompatMode == 1) {
            HDC hdc = GetDC(hwnd_);
            if (hdc) {
              BITMAPINFO bmi{};
              bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
              bmi.bmiHeader.biWidth = int(m.RowPitch / 4);
              bmi.bmiHeader.biHeight = -bh;  // top-down
              bmi.bmiHeader.biPlanes = 1;
              bmi.bmiHeader.biBitCount = 32;
              bmi.bmiHeader.biCompression = BI_RGB;
              StretchDIBits(hdc, 0, 0, bw, bh, 0, 0, bw, bh, m.pData, &bmi, DIB_RGB_COLORS, SRCCOPY);
              ReleaseDC(hwnd_, hdc);
            }
          }
          ctx->Unmap(gdiStage_.Get(), 0);
        }
      }
    }

    // 4) Blit to SwapChain (mode 0 = WGC-safe Flip no tearing; mode 2 = Tearing lowest latency)
    if (obsCompatMode != 1) {
      ctx->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
      D3D11_VIEWPORT vp{0, 0, float(bw), float(bh), 0, 1};
      ctx->RSSetViewports(1, &vp);
      D3D11_RECT sr{0, 0, bw, bh};
      ctx->RSSetScissorRects(1, &sr);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->IASetInputLayout(nullptr);
      ctx->VSSetShader(vs_.Get(), nullptr, 0);
      ctx->PSSetShader(psBlit_.Get(), nullptr, 0);
      ctx->PSSetSamplers(0, 1, smp_.GetAddressOf());
      ctx->PSSetShaderResources(0, 1, compSrv_.GetAddressOf());
      ctx->Draw(3, 0);
      ID3D11ShaderResourceView* nullSrv = nullptr;
      ctx->PSSetShaderResources(0, 1, &nullSrv);
      UINT pf = (obsCompatMode == 2 && tearingSupported) ? DXGI_PRESENT_ALLOW_TEARING : 0;
      sc_->Present(0, pf);
    }
  }

  void shutdown() {
    mjpeg.stop();
    vcam.close();
    spout.release();
    std::lock_guard<std::recursive_mutex> dl(d3dLock);
    gdiStage_.Reset();
    compSrv_.Reset(); compRtv_.Reset(); compTex_.Reset();
    cb_.Reset(); smp_.Reset(); psBlit_.Reset(); ps_.Reset(); vs_.Reset();
    rtv_.Reset(); sc_.Reset(); ctx.Reset(); dev.Reset();
  }

 private:
  HWND hwnd_ = nullptr;
  ComPtr<IDXGISwapChain1> sc_;
  ComPtr<ID3D11RenderTargetView> rtv_;
  ComPtr<ID3D11Texture2D> compTex_;
  ComPtr<ID3D11RenderTargetView> compRtv_;
  ComPtr<ID3D11ShaderResourceView> compSrv_;
  ComPtr<ID3D11Texture2D> gdiStage_;
  int stW_ = 0, stH_ = 0;
  ComPtr<ID3D11VertexShader> vs_;
  ComPtr<ID3D11PixelShader> ps_;
  ComPtr<ID3D11PixelShader> psBlit_;
  ComPtr<ID3D11SamplerState> smp_;
  ComPtr<ID3D11Buffer> cb_;
};

}  // namespace ssr
