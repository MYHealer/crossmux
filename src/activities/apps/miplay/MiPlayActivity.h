#pragma once

#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY

#include <cstdint>

#include <I18n.h>

#include "activities/Activity.h"
#include "components/Rect.h"

namespace miplay {
enum class PlayState : uint8_t;
}

// Dedicated MiPlay casting playback screen (portrait e-ink layout inspired by
// the circular cover + tonearm + transport controls of the 1.85" speaker UI).
class MiPlayActivity final : public Activity {
 public:
  explicit MiPlayActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("MiPlay", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override;

 private:
  void beginStartMiPlay();
  void openWifiPicker();
  void onWifiResult(const ActivityResult& result);
  void triggerCoverFetch(uint32_t coverRev, const char* url);
  void drawCoverArt(const Rect& box, bool useBitmap, miplay::PlayState state) const;
  void drawPlayIcon(const Rect& box, bool playing) const;

  bool wifiConnecting_ = false;
  uint32_t connectStartMs_ = 0;
  uint32_t lastRenderMs_ = 0;

  // Throttled dirty tracking so e-ink refreshes are not spammed.
  char lastTitle_[128] = {};
  char lastArtist_[128] = {};
  char lastCoverUrl_[640] = {};
  uint32_t lastCoverRev_ = 0;
  uint32_t lastCoverDoneSeen_ = 0;
  uint32_t lastAttemptedCoverRev_ = 0;
  int lastState_ = -1;
  int lastVolume_ = -1;
  uint64_t lastPosBucket_ = UINT64_MAX;
  bool lastRunning_ = false;
  bool lastConnected_ = false;
  bool lastAirkanRunning_ = false;
  bool lastAirkanLinked_ = false;
  bool lastWifiConnected_ = false;
  bool lastWifiConnecting_ = false;
  uint32_t lastTimerBucket_ = UINT32_MAX;
  bool cleanRefreshPending_ = true;     // first paint cleans the Apps screen underneath
  uint8_t fastRefreshesSinceClean_ = 0; // KOReader/ReaderRefresh-style periodic ghost cleanup
  StrId noticeStrId_ = StrId::STR_NONE_OPT;

  Rect coverRect_ = Rect(0, 0, 0, 0);
  Rect prevRect_ = Rect(0, 0, 0, 0);
  Rect playRect_ = Rect(0, 0, 0, 0);
  Rect nextRect_ = Rect(0, 0, 0, 0);
  Rect volMinusRect_ = Rect(0, 0, 0, 0);
  Rect volPlusRect_ = Rect(0, 0, 0, 0);
  Rect miplayToggleRect_ = Rect(0, 0, 0, 0);
  Rect airkanToggleRect_ = Rect(0, 0, 0, 0);
  Rect timerToggleRect_ = Rect(0, 0, 0, 0);
};

#endif  // CROSSMUX_CAP_MIPLAY
