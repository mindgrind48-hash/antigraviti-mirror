// Minimal zero-dependency DirectShow Virtual Camera filter ("ScreenShare Virtual Camera").
// Reads live BGRA frames from shared memory Local\ScreenShareVCamV2 written by ScreenShareReceiver.exe.
// Visible in OBS Studio (Video Capture Device), Discord, Zoom, Teams, Chrome, etc.
#include <windows.h>
#include <dshow.h>
#include <initguid.h>
#include <olectl.h>
#include <shlwapi.h>
#include <strsafe.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "vcam_shm.h"

// {9B43E6A1-4F2C-4D88-A517-C3E189D240B5}
DEFINE_GUID(CLSID_ScreenShareVCam,
  0x9b43e6a1, 0x4f2c, 0x4d88, 0xa5, 0x17, 0xc3, 0xe1, 0x89, 0xd2, 0x40, 0xb5);

static HRESULT dupWStr(const wchar_t* s, LPWSTR* out) {
  if (!out) return E_POINTER;
  size_t n = (wcslen(s) + 1) * sizeof(wchar_t);
  *out = static_cast<LPWSTR>(CoTaskMemAlloc(n));
  if (!*out) return E_OUTOFMEMORY;
  memcpy(*out, s, n);
  return S_OK;
}

static const wchar_t* kFilterName = L"ScreenShare Virtual Camera";
static HINSTANCE gInst = nullptr;
static std::atomic<long> gDllRefs{0};

static void fillRgb32MediaType(AM_MEDIA_TYPE* mt, int w, int h, int fps) {
  ZeroMemory(mt, sizeof(*mt));
  mt->majortype = MEDIATYPE_Video;
  mt->subtype = MEDIASUBTYPE_RGB32;
  mt->bFixedSizeSamples = TRUE;
  mt->bTemporalCompression = FALSE;
  mt->lSampleSize = ULONG(w * h * 4);
  mt->formattype = FORMAT_VideoInfo;
  mt->cbFormat = sizeof(VIDEOINFOHEADER);
  auto* vi = static_cast<VIDEOINFOHEADER*>(CoTaskMemAlloc(sizeof(VIDEOINFOHEADER)));
  ZeroMemory(vi, sizeof(*vi));
  vi->AvgTimePerFrame = 10000000LL / std::max(1, fps);
  vi->dwBitRate = DWORD(double(w) * double(h) * 32.0 * double(fps));
  vi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  vi->bmiHeader.biWidth = w;
  vi->bmiHeader.biHeight = h;  // positive = bottom-up RGB32 (maximally compatible with OBS/Discord/Zoom)
  vi->bmiHeader.biPlanes = 1;
  vi->bmiHeader.biBitCount = 32;
  vi->bmiHeader.biCompression = BI_RGB;
  vi->bmiHeader.biSizeImage = DWORD(w * h * 4);
  mt->pbFormat = reinterpret_cast<BYTE*>(vi);
}

static void freeMediaType(AM_MEDIA_TYPE& mt) {
  if (mt.cbFormat && mt.pbFormat) { CoTaskMemFree(mt.pbFormat); mt.pbFormat = nullptr; mt.cbFormat = 0; }
  if (mt.pUnk) { mt.pUnk->Release(); mt.pUnk = nullptr; }
}

static HRESULT copyMediaType(AM_MEDIA_TYPE* dst, const AM_MEDIA_TYPE* src) {
  if (!dst || !src) return E_POINTER;
  *dst = *src;
  dst->pUnk = nullptr;
  dst->pbFormat = nullptr;
  if (src->cbFormat && src->pbFormat) {
    dst->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(src->cbFormat));
    if (!dst->pbFormat) return E_OUTOFMEMORY;
    memcpy(dst->pbFormat, src->pbFormat, src->cbFormat);
  }
  return S_OK;
}

class VCamFilter;

class SimpleEnumMediaTypes : public IEnumMediaTypes {
 public:
  SimpleEnumMediaTypes(int w, int h, int fps, int idx = 0) : w_(w), h_(h), fps_(fps), idx_(idx) { gDllRefs++; }
  virtual ~SimpleEnumMediaTypes() { gDllRefs--; }
  STDMETHODIMP QueryInterface(REFIID r, void** pp) override {
    if (!pp) return E_POINTER;
    if (r == IID_IUnknown || r == IID_IEnumMediaTypes) { *pp = static_cast<IEnumMediaTypes*>(this); AddRef(); return S_OK; }
    *pp = nullptr; return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override { ULONG c = --ref_; if (!c) delete this; return c; }
  STDMETHODIMP Next(ULONG c, AM_MEDIA_TYPE** out, ULONG* fetched) override {
    if (!out) return E_POINTER;
    ULONG n = 0;
    while (n < c && idx_ < 2) {
      auto* mt = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
      if (!mt) break;
      if (idx_ == 0) fillRgb32MediaType(mt, w_, h_, fps_);
      else fillRgb32MediaType(mt, 1280, 720, 60);
      out[n++] = mt;
      idx_++;
    }
    if (fetched) *fetched = n;
    return n == c ? S_OK : S_FALSE;
  }
  STDMETHODIMP Skip(ULONG c) override { idx_ += int(c); return idx_ <= 2 ? S_OK : S_FALSE; }
  STDMETHODIMP Reset() override { idx_ = 0; return S_OK; }
  STDMETHODIMP Clone(IEnumMediaTypes** pp) override {
    if (!pp) return E_POINTER;
    *pp = new SimpleEnumMediaTypes(w_, h_, fps_, idx_);
    return S_OK;
  }
 private:
  std::atomic<ULONG> ref_{1};
  int w_, h_, fps_, idx_;
};

class VCamPin : public IPin, public IAMStreamConfig, public IKsPropertySet {
 public:
  explicit VCamPin(VCamFilter* parent);
  virtual ~VCamPin() { stopStream(); freeMediaType(mt_); closeShm(); gDllRefs--; }

  STDMETHODIMP QueryInterface(REFIID r, void** pp) override {
    if (!pp) return E_POINTER;
    if (r == IID_IUnknown || r == IID_IPin) *pp = static_cast<IPin*>(this);
    else if (r == IID_IAMStreamConfig) *pp = static_cast<IAMStreamConfig*>(this);
    else if (r == IID_IKsPropertySet) *pp = static_cast<IKsPropertySet*>(this);
    else { *pp = nullptr; return E_NOINTERFACE; }
    AddRef();
    return S_OK;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override { ULONG c = --ref_; if (!c) delete this; return c; }

  // IPin
  STDMETHODIMP Connect(IPin* recvPin, const AM_MEDIA_TYPE* pmt) override {
    if (!recvPin) return E_POINTER;
    if (connected_) return VFW_E_ALREADY_CONNECTED;
    AM_MEDIA_TYPE useMt{};
    if (pmt && pmt->majortype == MEDIATYPE_Video && pmt->subtype == MEDIASUBTYPE_RGB32 &&
        pmt->formattype == FORMAT_VideoInfo && pmt->pbFormat) {
      copyMediaType(&useMt, pmt);
      auto* vi = reinterpret_cast<VIDEOINFOHEADER*>(useMt.pbFormat);
      w_ = std::max(16, int(vi->bmiHeader.biWidth));
      h_ = std::max(16, std::abs(int(vi->bmiHeader.biHeight)));
      if (vi->AvgTimePerFrame > 0) fps_ = int(std::clamp<LONGLONG>(10000000LL / vi->AvgTimePerFrame, 15, 60));
    } else {
      fillRgb32MediaType(&useMt, w_, h_, fps_);
    }
    IMemInputPin* mip = nullptr;
    if (FAILED(recvPin->QueryInterface(IID_IMemInputPin, reinterpret_cast<void**>(&mip)))) {
      freeMediaType(useMt);
      return VFW_E_TYPE_NOT_ACCEPTED;
    }
    if (FAILED(recvPin->ReceiveConnection(static_cast<IPin*>(this), &useMt))) {
      mip->Release();
      freeMediaType(useMt);
      return VFW_E_TYPE_NOT_ACCEPTED;
    }
    IMemAllocator* alloc = nullptr;
    if (FAILED(mip->GetAllocator(&alloc)) || !alloc) {
      CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&alloc));
    }
    if (alloc) {
      ALLOCATOR_PROPERTIES req{}, act{};
      req.cBuffers = 2;
      req.cbBuffer = long(w_ * h_ * 4);
      req.cbAlign = 1;
      alloc->SetProperties(&req, &act);
      mip->NotifyAllocator(alloc, FALSE);
    }
    freeMediaType(mt_);
    mt_ = useMt;
    connected_ = recvPin; connected_->AddRef();
    memPin_ = mip;
    alloc_ = alloc;
    return S_OK;
  }
  STDMETHODIMP ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
  STDMETHODIMP Disconnect() override {
    stopStream();
    if (alloc_) { alloc_->Release(); alloc_ = nullptr; }
    if (memPin_) { memPin_->Release(); memPin_ = nullptr; }
    if (connected_) { connected_->Release(); connected_ = nullptr; }
    return S_OK;
  }
  STDMETHODIMP ConnectedTo(IPin** pp) override {
    if (!pp) return E_POINTER;
    if (!connected_) { *pp = nullptr; return VFW_E_NOT_CONNECTED; }
    *pp = connected_; connected_->AddRef(); return S_OK;
  }
  STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
    if (!connected_) return VFW_E_NOT_CONNECTED;
    return copyMediaType(pmt, &mt_);
  }
  STDMETHODIMP QueryPinInfo(PIN_INFO* info) override;
  STDMETHODIMP QueryDirection(PIN_DIRECTION* dir) override { if (!dir) return E_POINTER; *dir = PINDIR_OUTPUT; return S_OK; }
  STDMETHODIMP QueryId(LPWSTR* id) override { return dupWStr(L"Out", id); }
  STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* mt) override {
    if (!mt) return E_POINTER;
    return (mt->majortype == MEDIATYPE_Video && mt->subtype == MEDIASUBTYPE_RGB32) ? S_OK : S_FALSE;
  }
  STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** pp) override {
    if (!pp) return E_POINTER;
    *pp = new SimpleEnumMediaTypes(w_, h_, fps_);
    return S_OK;
  }
  STDMETHODIMP QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
  STDMETHODIMP EndOfStream() override { return S_OK; }
  STDMETHODIMP BeginFlush() override { return S_OK; }
  STDMETHODIMP EndFlush() override { return S_OK; }
  STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

  // IAMStreamConfig
  STDMETHODIMP SetFormat(AM_MEDIA_TYPE* pmt) override {
    if (!pmt || pmt->formattype != FORMAT_VideoInfo || !pmt->pbFormat) return E_INVALIDARG;
    auto* vi = reinterpret_cast<VIDEOINFOHEADER*>(pmt->pbFormat);
    w_ = std::clamp(int(vi->bmiHeader.biWidth), 160, 1920);
    h_ = std::clamp(std::abs(int(vi->bmiHeader.biHeight)), 120, 1920);
    if (vi->AvgTimePerFrame > 0) fps_ = int(std::clamp<LONGLONG>(10000000LL / vi->AvgTimePerFrame, 15, 60));
    freeMediaType(mt_);
    fillRgb32MediaType(&mt_, w_, h_, fps_);
    return S_OK;
  }
  STDMETHODIMP GetFormat(AM_MEDIA_TYPE** ppmt) override {
    if (!ppmt) return E_POINTER;
    *ppmt = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
    fillRgb32MediaType(*ppmt, w_, h_, fps_);
    return S_OK;
  }
  STDMETHODIMP GetNumberOfCapabilities(int* count, int* size) override {
    if (!count || !size) return E_POINTER;
    *count = 2; *size = sizeof(VIDEO_STREAM_CONFIG_CAPS); return S_OK;
  }
  STDMETHODIMP GetStreamCaps(int idx, AM_MEDIA_TYPE** ppmt, BYTE* scc) override {
    if (idx < 0 || idx >= 2 || !ppmt || !scc) return E_INVALIDARG;
    int w = (idx == 0) ? 1920 : 1280;
    int h = (idx == 0) ? 1080 : 720;
    *ppmt = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
    fillRgb32MediaType(*ppmt, w, h, 60);
    auto* c = reinterpret_cast<VIDEO_STREAM_CONFIG_CAPS*>(scc);
    ZeroMemory(c, sizeof(*c));
    c->guid = FORMAT_VideoInfo;
    c->VideoStandard = AnalogVideo_None;
    c->InputSize = {w, h};
    c->MinCroppingSize = {160, 120};
    c->MaxCroppingSize = {1920, 1920};
    c->MinOutputSize = {160, 120};
    c->MaxOutputSize = {1920, 1920};
    c->OutputGranularityX = 2;
    c->OutputGranularityY = 2;
    c->MinFrameInterval = 10000000LL / 60;
    c->MaxFrameInterval = 10000000LL / 15;
    return S_OK;
  }

  // IKsPropertySet
  STDMETHODIMP Set(REFGUID, DWORD, LPVOID, DWORD, LPVOID, DWORD) override { return E_NOTIMPL; }
  STDMETHODIMP Get(REFGUID guidSet, DWORD propId, LPVOID, DWORD, LPVOID out, DWORD outSz, DWORD* returned) override {
    if (guidSet != AMPROPSETID_Pin || propId != AMPROPERTY_PIN_CATEGORY) return E_PROP_SET_UNSUPPORTED;
    if (!out || outSz < sizeof(GUID)) return E_POINTER;
    *reinterpret_cast<GUID*>(out) = PIN_CATEGORY_CAPTURE;
    if (returned) *returned = sizeof(GUID);
    return S_OK;
  }
  STDMETHODIMP QuerySupported(REFGUID guidSet, DWORD propId, DWORD* support) override {
    if (guidSet == AMPROPSETID_Pin && propId == AMPROPERTY_PIN_CATEGORY) {
      if (support) *support = KSPROPERTY_SUPPORT_GET;
      return S_OK;
    }
    return E_PROP_SET_UNSUPPORTED;
  }

  void startStream() {
    if (streaming_.exchange(true)) return;
    if (!connected_ || !memPin_ || !alloc_) { streaming_ = false; return; }
    alloc_->Commit();
    thread_ = std::thread([this] { streamLoop(); });
  }
  void stopStream() {
    if (!streaming_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
    if (alloc_) alloc_->Decommit();
  }

 private:
  void openShm() {
    if (shmView_) return;
    shm_ = OpenFileMappingW(FILE_MAP_READ, FALSE, vcam::kShmName);
    if (!shm_) return;
    shmView_ = static_cast<const uint8_t*>(MapViewOfFile(shm_, FILE_MAP_READ, 0, 0, vcam::kTotalShmBytes));
    if (!shmView_) { CloseHandle(shm_); shm_ = nullptr; }
  }
  void closeShm() {
    if (shmView_) { UnmapViewOfFile(shmView_); shmView_ = nullptr; }
    if (shm_) { CloseHandle(shm_); shm_ = nullptr; }
  }

  void streamLoop() {
    const int intervalMs = std::max(10, 1000 / std::max(15, fps_));
    REFERENCE_TIME rt = 0;
    const REFERENCE_TIME step = 10000000LL / std::max(15, fps_);
    while (streaming_) {
      openShm();
      IMediaSample* smp = nullptr;
      if (SUCCEEDED(alloc_->GetBuffer(&smp, nullptr, nullptr, 0)) && smp) {
        BYTE* dst = nullptr;
        if (SUCCEEDED(smp->GetPointer(&dst)) && dst) {
          const int dw = w_, dh = h_, dStride = dw * 4;
          bool copied = false;
          if (shmView_) {
            const auto* hdr = reinterpret_cast<const vcam::SharedHeader*>(shmView_);
            uint32_t s1 = hdr->seq;
            if (hdr->magic == vcam::kMagic && (s1 & 1) == 0 && hdr->width > 0 && hdr->height > 0 &&
                hdr->width <= vcam::kMaxW && hdr->height <= vcam::kMaxH) {
              const uint32_t sw = hdr->width, sh = hdr->height, ss = hdr->stride;
              const uint8_t* src = shmView_ + sizeof(vcam::SharedHeader);
              // Clear black border, fit-scale source bottom-up into output BGRA
              ZeroMemory(dst, size_t(dStride) * size_t(dh));
              double scale = std::min(double(dw) / double(sw), double(dh) / double(sh));
              int vw = std::max(1, int(sw * scale));
              int vh = std::max(1, int(sh * scale));
              int ox = (dw - vw) / 2;
              int oy = (dh - vh) / 2;
              for (int y = 0; y < vh; ++y) {
                int sy = std::min<int>(int(sh) - 1, int(double(y) / scale));
                int dy = (dh - 1) - (oy + y);  // bottom-up RGB32
                if (dy < 0 || dy >= dh) continue;
                const uint32_t* sRow = reinterpret_cast<const uint32_t*>(src + size_t(sy) * ss);
                uint32_t* dRow = reinterpret_cast<uint32_t*>(dst + size_t(dy) * dStride) + ox;
                for (int x = 0; x < vw; ++x) {
                  int sx = std::min<int>(int(sw) - 1, int(double(x) / scale));
                  dRow[x] = sRow[sx];
                }
              }
              copied = true;
            }
          }
          if (!copied) ZeroMemory(dst, size_t(dStride) * size_t(dh));
          smp->SetActualDataLength(dStride * dh);
          REFERENCE_TIME tEnd = rt + step;
          smp->SetTime(&rt, &tEnd);
          rt = tEnd;
          smp->SetSyncPoint(TRUE);
          memPin_->Receive(smp);
        }
        smp->Release();
      }
      Sleep(DWORD(intervalMs));
    }
  }

  std::atomic<ULONG> ref_{1};
  VCamFilter* parent_;
  IPin* connected_ = nullptr;
  IMemInputPin* memPin_ = nullptr;
  IMemAllocator* alloc_ = nullptr;
  AM_MEDIA_TYPE mt_{};
  int w_ = 1920, h_ = 1080, fps_ = 60;
  std::atomic<bool> streaming_{false};
  std::thread thread_;
  HANDLE shm_ = nullptr;
  const uint8_t* shmView_ = nullptr;
};

class SimpleEnumPins : public IEnumPins {
 public:
  explicit SimpleEnumPins(VCamPin* pin, int idx = 0) : pin_(pin), idx_(idx) { if (pin_) pin_->AddRef(); gDllRefs++; }
  virtual ~SimpleEnumPins() { if (pin_) pin_->Release(); gDllRefs--; }
  STDMETHODIMP QueryInterface(REFIID r, void** pp) override {
    if (!pp) return E_POINTER;
    if (r == IID_IUnknown || r == IID_IEnumPins) { *pp = static_cast<IEnumPins*>(this); AddRef(); return S_OK; }
    *pp = nullptr; return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override { ULONG c = --ref_; if (!c) delete this; return c; }
  STDMETHODIMP Next(ULONG c, IPin** out, ULONG* fetched) override {
    if (!out) return E_POINTER;
    ULONG n = 0;
    if (c > 0 && idx_ == 0 && pin_) { out[0] = pin_; pin_->AddRef(); n = 1; idx_ = 1; }
    if (fetched) *fetched = n;
    return n == c ? S_OK : S_FALSE;
  }
  STDMETHODIMP Skip(ULONG c) override { idx_ += int(c); return idx_ <= 1 ? S_OK : S_FALSE; }
  STDMETHODIMP Reset() override { idx_ = 0; return S_OK; }
  STDMETHODIMP Clone(IEnumPins** pp) override { if (!pp) return E_POINTER; *pp = new SimpleEnumPins(pin_, idx_); return S_OK; }
 private:
  std::atomic<ULONG> ref_{1};
  VCamPin* pin_;
  int idx_;
};

class VCamFilter : public IBaseFilter {
 public:
  VCamFilter() : pin_(new VCamPin(this)) { gDllRefs++; }
  virtual ~VCamFilter() { if (pin_) pin_->Release(); if (graph_) graph_->Release(); gDllRefs--; }
  STDMETHODIMP QueryInterface(REFIID r, void** pp) override {
    if (!pp) return E_POINTER;
    if (r == IID_IUnknown || r == IID_IPersist || r == IID_IMediaFilter || r == IID_IBaseFilter) {
      *pp = static_cast<IBaseFilter*>(this); AddRef(); return S_OK;
    }
    *pp = nullptr; return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
  STDMETHODIMP_(ULONG) Release() override { ULONG c = --ref_; if (!c) delete this; return c; }
  STDMETHODIMP GetClassID(CLSID* id) override { if (!id) return E_POINTER; *id = CLSID_ScreenShareVCam; return S_OK; }
  STDMETHODIMP Stop() override { state_ = State_Stopped; pin_->stopStream(); return S_OK; }
  STDMETHODIMP Pause() override { state_ = State_Paused; return S_OK; }
  STDMETHODIMP Run(REFERENCE_TIME) override { state_ = State_Running; pin_->startStream(); return S_OK; }
  STDMETHODIMP GetState(DWORD, FILTER_STATE* st) override { if (!st) return E_POINTER; *st = state_; return S_OK; }
  STDMETHODIMP SetSyncSource(IReferenceClock* c) override {
    if (clock_) clock_->Release(); clock_ = c; if (clock_) clock_->AddRef(); return S_OK;
  }
  STDMETHODIMP GetSyncSource(IReferenceClock** c) override {
    if (!c) return E_POINTER; *c = clock_; if (clock_) clock_->AddRef(); return S_OK;
  }
  STDMETHODIMP EnumPins(IEnumPins** pp) override { if (!pp) return E_POINTER; *pp = new SimpleEnumPins(pin_); return S_OK; }
  STDMETHODIMP FindPin(LPCWSTR, IPin** pp) override { if (!pp) return E_POINTER; *pp = pin_; pin_->AddRef(); return S_OK; }
  STDMETHODIMP QueryFilterInfo(FILTER_INFO* fi) override {
    if (!fi) return E_POINTER;
    StringCchCopyW(fi->achName, MAX_FILTER_NAME, name_);
    fi->pGraph = graph_; if (graph_) graph_->AddRef();
    return S_OK;
  }
  STDMETHODIMP JoinFilterGraph(IFilterGraph* g, LPCWSTR n) override {
    if (graph_) graph_->Release();
    graph_ = g;
    if (graph_) graph_->AddRef();
    if (n) StringCchCopyW(name_, MAX_FILTER_NAME, n);
    return S_OK;
  }
  STDMETHODIMP QueryVendorInfo(LPWSTR* s) override { return dupWStr(L"ScreenShare Pro", s); }
 private:
  std::atomic<ULONG> ref_{1};
  FILTER_STATE state_ = State_Stopped;
  VCamPin* pin_;
  IFilterGraph* graph_ = nullptr;
  IReferenceClock* clock_ = nullptr;
  wchar_t name_[MAX_FILTER_NAME] = L"ScreenShare Virtual Camera";
};

VCamPin::VCamPin(VCamFilter* parent) : parent_(parent) {
  fillRgb32MediaType(&mt_, w_, h_, fps_);
  gDllRefs++;
}
STDMETHODIMP VCamPin::QueryPinInfo(PIN_INFO* info) {
  if (!info) return E_POINTER;
  info->pFilter = parent_;
  if (parent_) parent_->AddRef();
  info->dir = PINDIR_OUTPUT;
  StringCchCopyW(info->achName, MAX_PIN_NAME, L"Capture");
  return S_OK;
}

class VCamFactory : public IClassFactory {
 public:
  STDMETHODIMP QueryInterface(REFIID r, void** pp) override {
    if (!pp) return E_POINTER;
    if (r == IID_IUnknown || r == IID_IClassFactory) { *pp = static_cast<IClassFactory*>(this); AddRef(); return S_OK; }
    *pp = nullptr; return E_NOINTERFACE;
  }
  STDMETHODIMP_(ULONG) AddRef() override { return 2; }
  STDMETHODIMP_(ULONG) Release() override { return 1; }
  STDMETHODIMP CreateInstance(IUnknown* outer, REFIID r, void** pp) override {
    if (outer) return CLASS_E_NOAGGREGATION;
    auto* f = new VCamFilter();
    HRESULT hr = f->QueryInterface(r, pp);
    f->Release();
    return hr;
  }
  STDMETHODIMP LockServer(BOOL lock) override { if (lock) gDllRefs++; else gDllRefs--; return S_OK; }
};
static VCamFactory gFactory;

BOOL APIENTRY DllMain(HINSTANCE hi, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) { gInst = hi; DisableThreadLibraryCalls(hi); }
  return TRUE;
}
STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
  if (rclsid != CLSID_ScreenShareVCam) return CLASS_E_CLASSNOTAVAILABLE;
  return gFactory.QueryInterface(riid, ppv);
}
STDAPI DllCanUnloadNow() { return gDllRefs.load() == 0 ? S_OK : S_FALSE; }

static HRESULT registerFilter(bool reg) {
  wchar_t modPath[MAX_PATH]{};
  GetModuleFileNameW(gInst, modPath, MAX_PATH);
  wchar_t clsidStr[64]{};
  StringFromGUID2(CLSID_ScreenShareVCam, clsidStr, 64);
  std::wstring key = std::wstring(L"CLSID\\") + clsidStr;

  if (!reg) {
    CoInitialize(nullptr);
    IFilterMapper2* fm = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fm)))) {
      fm->UnregisterFilter(&CLSID_VideoInputDeviceCategory, kFilterName, CLSID_ScreenShareVCam);
      fm->Release();
    }
    CoUninitialize();
    RegDeleteTreeW(HKEY_CLASSES_ROOT, key.c_str());
    return S_OK;
  }

  HKEY hk = nullptr;
  if (RegCreateKeyExW(HKEY_CLASSES_ROOT, key.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hk, nullptr) != ERROR_SUCCESS)
    return SELFREG_E_CLASS;
  RegSetValueExW(hk, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(kFilterName), DWORD((wcslen(kFilterName) + 1) * 2));
  HKEY hSub = nullptr;
  if (RegCreateKeyExW(hk, L"InprocServer32", 0, nullptr, 0, KEY_WRITE, nullptr, &hSub, nullptr) == ERROR_SUCCESS) {
    RegSetValueExW(hSub, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(modPath), DWORD((wcslen(modPath) + 1) * 2));
    const wchar_t* model = L"Both";
    RegSetValueExW(hSub, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(model), DWORD((wcslen(model) + 1) * 2));
    RegCloseKey(hSub);
  }
  RegCloseKey(hk);

  CoInitialize(nullptr);
  IFilterMapper2* fm = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fm));
  if (SUCCEEDED(hr)) {
    REGPINTYPES pinTypes = {&MEDIATYPE_Video, &MEDIASUBTYPE_RGB32};
    REGFILTERPINS2 pins{};
    pins.dwFlags = REG_PINFLAG_B_OUTPUT;
    pins.cInstances = 1;
    pins.nMediaTypes = 1;
    pins.lpMediaType = &pinTypes;
    pins.clsPinCategory = &PIN_CATEGORY_CAPTURE;
    REGFILTER2 rf2{};
    rf2.dwVersion = 2;
    rf2.dwMerit = MERIT_DO_NOT_USE;
    rf2.cPins2 = 1;
    rf2.rgPins2 = &pins;
    hr = fm->RegisterFilter(CLSID_ScreenShareVCam, kFilterName, nullptr, &CLSID_VideoInputDeviceCategory, kFilterName, &rf2);
    fm->Release();
  }
  CoUninitialize();
  return hr;
}

STDAPI DllRegisterServer() { return registerFilter(true); }
STDAPI DllUnregisterServer() { return registerFilter(false); }
