#pragma once

#include <cstdint>

// E-ink-friendly album art halftone (borrowed from classic print halftoning and
// CrossInk/EDCBook-style contrast preprocessing):
//   1. Black/white point stretch [12..244] -> [0..255]: paper whites become pure
//      white (no residual gray floor that ghosts on subsequent FAST_REFRESH),
//      deep shadows become solid ink (no noisy white pinholes in dark cover areas).
//   2. 4x4 Bayer ordered dithering (17 tonal levels): regular halftone screen
//      looks noticeably smoother and cleaner on 235 PPI e-ink than random
//      Floyd-Steinberg speckle, yet renders purely into the 1-bit framebuffer so
//      NO extra grayscale-plane pass or differential-baseline resync is needed.
namespace miplay_halftone {

inline uint8_t stretchContrast(const uint8_t lum) {
  if (lum <= 12) return 0;
  if (lum >= 244) return 255;
  return static_cast<uint8_t>(((static_cast<uint32_t>(lum) - 12u) * 255u + 116u) / 232u);
}

// True = draw black ink dot, false = leave white.
inline bool isInk(const int screenX, const int screenY, const uint8_t lum) {
  static constexpr uint8_t kBayer4x4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
  const uint8_t v = stretchContrast(lum);
  const uint8_t threshold = static_cast<uint8_t>(kBayer4x4[((screenY & 3) << 2) | (screenX & 3)] * 16 + 8);
  return static_cast<uint32_t>(255u - v) > threshold;
}

}  // namespace miplay_halftone
