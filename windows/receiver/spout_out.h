#pragma once
#include <d3d11.h>

#ifdef HAVE_SPOUT2
#include "SpoutDX.h"
#endif

namespace ssr {

// Zero-copy VRAM GPU texture sender for OBS Studio (requires OBS-Spout2-Plugin).
// 0% CPU, <0.05 ms latency, works even when the preview window is minimized!
class SpoutOut {
 public:
  bool enabled = true;

  bool available() const {
#ifdef HAVE_SPOUT2
    return true;
#else
    return false;
#endif
  }

  void init(ID3D11Device* dev) {
#ifdef HAVE_SPOUT2
    if (!dev || initialized_) return;
    spout_.OpenDirectX11(dev);
    spout_.SetSenderName("ScreenShare Pro");
    initialized_ = true;
#else
    (void)dev;
#endif
  }

  void send(ID3D11Texture2D* tex) {
#ifdef HAVE_SPOUT2
    if (!enabled || !initialized_ || !tex) return;
    spout_.SendTexture(tex);
#else
    (void)tex;
#endif
  }

  void release() {
#ifdef HAVE_SPOUT2
    if (!initialized_) return;
    spout_.ReleaseSender();
    spout_.CloseDirectX11();
    initialized_ = false;
#endif
  }

  ~SpoutOut() { release(); }

 private:
#ifdef HAVE_SPOUT2
  spoutDX spout_;
  bool initialized_ = false;
#endif
};

}  // namespace ssr
