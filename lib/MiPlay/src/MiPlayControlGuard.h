#pragma once

#include <stdint.h>

namespace miplay_ctrl {

// Debounces repeated same-direction track-skip commands caused by remote key
// auto-repeat or contact bounce (<250 ms), while always allowing direction
// reversals and deliberate presses spaced >=250 ms apart.
class TrackSkipDebouncer {
 public:
  bool accept(const int direction, const uint32_t nowMs) {
    if (direction == lastDir_ && lastMs_ != 0 &&
        static_cast<uint32_t>(nowMs - lastMs_) < kWindowMs) {
      return false;
    }
    lastDir_ = direction;
    lastMs_ = nowMs;
    return true;
  }

 private:
  static constexpr uint32_t kWindowMs = 250;
  uint32_t lastMs_ = 0;
  int lastDir_ = 0;
};

}  // namespace miplay_ctrl
