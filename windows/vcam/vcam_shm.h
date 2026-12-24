#pragma once
#include <cstdint>

namespace vcam {

// Shared memory layout between ScreenShareReceiver.exe (writer) and ScreenShareVCam.dll (reader).
static constexpr wchar_t kShmName[] = L"Local\\ScreenShareVCamV2";
static constexpr uint32_t kMagic = 0x53564332u;  // "SVC2"
static constexpr uint32_t kMaxW = 1920;
static constexpr uint32_t kMaxH = 1920;
static constexpr uint32_t kMaxPixelsBytes = kMaxW * kMaxH * 4;

struct alignas(16) SharedHeader {
  volatile uint32_t magic;
  volatile uint32_t seq;        // Incremented after writing a full frame (odd = writing, even = ready)
  volatile uint32_t width;
  volatile uint32_t height;
  volatile uint32_t stride;     // Always width * 4 (BGRA)
  volatile uint32_t fps;        // Target fps (e.g. 60)
  volatile uint64_t timestampNs;
};

static constexpr size_t kTotalShmBytes = sizeof(SharedHeader) + kMaxPixelsBytes;

}  // namespace vcam
