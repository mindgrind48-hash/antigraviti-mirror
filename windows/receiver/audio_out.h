#pragma once
#include "common.h"
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace ssr {

// Low-latency WASAPI shared-mode stereo audio renderer (48 kHz).
// Mixes App (game) audio and Mic audio with independent mute/gain and drift capping (~100 ms max buffer).
class AudioOut {
 public:
  std::atomic<bool> mute{false};
  std::atomic<float> masterGain{1.0f};
  std::atomic<bool> appEnabled{true};
  std::atomic<bool> micEnabled{false};
  std::atomic<bool> active{false};

  ~AudioOut() { stop(); }

  void start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread([this] { run(); });
  }

  void stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
  }

  void pushPcmS16(int source, const uint8_t* data, size_t bytes, uint32_t sampleRate, uint8_t channels) {
    if (!data || bytes < 2 || channels < 1 || channels > 2) return;
    if (source == 0 && !appEnabled.load()) return;
    if (source == 1 && !micEnabled.load()) return;
    const int16_t* s = reinterpret_cast<const int16_t*>(data);
    size_t frames = bytes / (size_t(channels) * 2);
    if (frames == 0) return;

    std::lock_guard<std::mutex> lk(mu_);
    auto& q = (source == 0) ? appQ_ : micQ_;
    // Convert to stereo float32 @ 48 kHz (simple fast linear resample if sender rate != 48000)
    const double step = double(sampleRate) / 48000.0;
    size_t outFrames = (sampleRate == 48000) ? frames : size_t(double(frames) / step);
    for (size_t i = 0; i < outFrames; ++i) {
      size_t idx = (sampleRate == 48000) ? i : std::min(size_t(double(i) * step), frames - 1);
      float l = float(s[idx * channels]) / 32768.0f;
      float r = (channels == 2) ? (float(s[idx * channels + 1]) / 32768.0f) : l;
      q.push_back(l);
      q.push_back(r);
    }
    // Cap latency to ~120 ms (48000 * 0.12 * 2 floats = 11520)
    constexpr size_t kMaxSamples = 48000 / 1000 * 120 * 2;
    if (q.size() > kMaxSamples) {
      size_t drop = q.size() - (kMaxSamples / 2);
      drop &= ~size_t(1);  // keep L/R aligned
      q.erase(q.begin(), q.begin() + std::ptrdiff_t(drop));
    }
  }

  void clear() {
    std::lock_guard<std::mutex> lk(mu_);
    appQ_.clear();
    micQ_.clear();
  }

 private:
  void run() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIdx = 0;
    HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    while (running_) {
      Microsoft::WRL::ComPtr<IMMDeviceEnumerator> en;
      if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        Sleep(500);
        continue;
      }
      Microsoft::WRL::ComPtr<IMMDevice> dev;
      if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) {
        Sleep(500);
        continue;
      }
      Microsoft::WRL::ComPtr<IAudioClient> ac;
      if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac.GetAddressOf())))) {
        Sleep(500);
        continue;
      }
      WAVEFORMATEX wf{};
      wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
      wf.nChannels = 2;
      wf.nSamplesPerSec = 48000;
      wf.wBitsPerSample = 32;
      wf.nBlockAlign = wf.nChannels * wf.wBitsPerSample / 8;
      wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;

      REFERENCE_TIME dur = 400000;  // 40 ms
      DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
      if (FAILED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, dur, 0, &wf, nullptr))) {
        Sleep(500);
        continue;
      }
      UINT32 bufFrames = 0;
      ac->GetBufferSize(&bufFrames);
      Microsoft::WRL::ComPtr<IAudioRenderClient> rc;
      if (FAILED(ac->GetService(IID_PPV_ARGS(&rc)))) {
        Sleep(500);
        continue;
      }
      if (FAILED(ac->Start())) {
        Sleep(500);
        continue;
      }
      active = true;
      bool deviceOk = true;
      while (running_ && deviceOk) {
        UINT32 pad = 0;
        if (FAILED(ac->GetCurrentPadding(&pad))) { deviceOk = false; break; }
        UINT32 avail = (bufFrames > pad) ? (bufFrames - pad) : 0;
        if (avail > 0) {
          BYTE* data = nullptr;
          if (SUCCEEDED(rc->GetBuffer(avail, &data))) {
            float* out = reinterpret_cast<float*>(data);
            const bool isMute = mute.load();
            const float gain = isMute ? 0.0f : masterGain.load();
            std::lock_guard<std::mutex> lk(mu_);
            for (UINT32 i = 0; i < avail; ++i) {
              float l = 0, r = 0;
              if (appQ_.size() >= 2) { l += appQ_.front(); appQ_.pop_front(); r += appQ_.front(); appQ_.pop_front(); }
              if (micQ_.size() >= 2) { l += micQ_.front(); micQ_.pop_front(); r += micQ_.front(); micQ_.pop_front(); }
              out[i * 2] = std::clamp(l * gain, -1.0f, 1.0f);
              out[i * 2 + 1] = std::clamp(r * gain, -1.0f, 1.0f);
            }
            rc->ReleaseBuffer(avail, 0);
          } else {
            deviceOk = false;
          }
        }
        Sleep(4);
      }
      ac->Stop();
      active = false;
      if (running_) Sleep(200);
    }
    if (mm) AvRevertMmThreadCharacteristics(mm);
    CoUninitialize();
  }

  std::atomic<bool> running_{false};
  std::thread thread_;
  std::mutex mu_;
  std::deque<float> appQ_;
  std::deque<float> micQ_;
};

}  // namespace ssr
