#pragma once

#include <I18n.h>
#include <MiPlay.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// Shared presets & label helpers for the MiPlay sleep timer and volume picker.
// Used by MiPlayActivity, EpubReaderMenuActivity and the reader's More overlay
// so every surface offers identical choices and labels.
namespace miplay {

constexpr int kSleepTimerChoices[] = {0, 15, 30, 45, 60};
constexpr int kSleepTimerChoiceCount = 5;
constexpr int kVolumeChoices[] = {0, 20, 40, 60, 80, 100};
constexpr int kVolumeChoiceCount = 6;

inline const StrId* sleepTimerOptionIds() {
  static const StrId ids[kSleepTimerChoiceCount] = {StrId::STR_STATE_OFF, StrId::STR_MIN_15, StrId::STR_MIN_30,
                                                    StrId::STR_MIN_45, StrId::STR_MIN_60};
  return ids;
}

inline int sleepTimerChoiceIndex() {
  const int mins = sleepTimerMinutes();
  for (int i = 0; i < kSleepTimerChoiceCount; ++i) {
    if (kSleepTimerChoices[i] == mins) return i;
  }
  return 0;
}

// Next preset in a tap-to-cycle sequence (Off -> 15 -> 30 -> 45 -> 60 -> Off).
inline int nextSleepTimerMinutes() {
  const int cur = sleepTimerChoiceIndex();
  return kSleepTimerChoices[(cur + 1) % kSleepTimerChoiceCount];
}

inline const char* sleepTimerValueStr() {
  return I18N.get(sleepTimerOptionIds()[sleepTimerChoiceIndex()]);
}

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

// Compact label for the player's 3-column bottom bar, e.g. "定时: 关" or "定时 14min".
inline void formatSleepTimerCompact(char* buf, size_t bufSize) {
  const uint32_t remSec = sleepTimerRemainingSec();
  if (remSec == 0 || sleepTimerMinutes() == 0) {
    snprintf(buf, bufSize, "%s: %s", I18N.get(StrId::STR_MIPLAY_TIMER), I18N.get(StrId::STR_STATE_OFF));
  } else {
    const uint32_t minsUp = (remSec + 59) / 60;
    snprintf(buf, bufSize, "%s %umin", I18N.get(StrId::STR_MIPLAY_TIMER), static_cast<unsigned>(minsUp));
  }
}

// Minute-granularity bucket used by MiPlayActivity to throttle countdown redraws
// to at most once per minute while a timer is running.
inline uint32_t sleepTimerDisplayBucket() {
  const uint32_t remSec = sleepTimerRemainingSec();
  if (remSec == 0 || sleepTimerMinutes() == 0) return 0;
  return (remSec + 59) / 60;
}

}  // namespace miplay
