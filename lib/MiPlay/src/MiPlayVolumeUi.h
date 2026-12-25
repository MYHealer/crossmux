#pragma once

#include <I18n.h>
#include <MiPlay.h>

#include <string>
#include <vector>

// Shared volume picker and playback-state label helpers for the reader menu
// and reader touch "More" overlay. Pure music controls -- no timers.
namespace miplay {

constexpr int kVolumeChoices[] = {0, 20, 40, 60, 80, 100};
constexpr int kVolumeChoiceCount = 6;

inline int volumeChoiceIndex() {
  const int vol = static_cast<int>(snapshot().volume);
  int best = 0;
  int bestDiff = 1000;
  for (int i = 0; i < kVolumeChoiceCount; ++i) {
    const int d = vol > kVolumeChoices[i] ? vol - kVolumeChoices[i] : kVolumeChoices[i] - vol;
    if (d < bestDiff) {
      bestDiff = d;
      best = i;
    }
  }
  return best;
}

inline std::vector<std::string> volumeOptionLabels() {
  std::vector<std::string> out;
  out.reserve(kVolumeChoiceCount);
  for (int i = 0; i < kVolumeChoiceCount; ++i) out.push_back(std::to_string(kVolumeChoices[i]) + "%");
  return out;
}

// Persistent I18N pointer, safe for fui::ListItem::value.
inline const char* playStateValueStr() {
  const PlayState st = snapshot().state;
  if (st == PlayState::Playing) return I18N.get(StrId::STR_MIPLAY_PLAYING);
  if (st == PlayState::Paused) return I18N.get(StrId::STR_MIPLAY_PAUSED);
  return I18N.get(StrId::STR_MIPLAY_STOPPED);
}

}  // namespace miplay
