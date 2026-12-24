#pragma once

#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY

#include <cstdint>

#include <I18n.h>

#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "components/Rect.h"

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
  void closePlayerToPrevious();
  void toggleAirkan();
  void toggleMiPlayReceiver();
  void openSettingsPopup();
  void triggerCoverFetch(uint32_t coverRev, const char* url);
  void drawCoverArt(const Rect& box) const;

  OptionPopup optionPopup;
  bool wifiConnecting_ = false;
  uint32_t connectStartMs_ = 0;
  StrId noticeStrId_ = StrId::STR_NONE_OPT;

  uint32_t lastRenderMs_ = 0;
  uint64_t lastPosBucket_ = UINT64_MAX;
  uint32_t lastCoverRev_ = UINT32_MAX;
  uint32_t lastAttemptedCoverRev_ = UINT32_MAX;
  uint32_t lastCoverDoneSeen_ = 0;
  char lastTitle_[128] = {};
  char lastArtist_[128] = {};
  char lastCoverUrl_[640] = {};
  int lastState_ = -1;
  int lastVolume_ = -1;
  bool lastRunning_ = false;
  bool lastConnected_ = false;
  bool lastMediaActive_ = false;
  bool lastAirkanRunning_ = false;
  bool lastAirkanLinked_ = false;
  bool lastWifiConnected_ = false;
  bool lastWifiConnecting_ = false;
  bool cleanRefreshPending_ = true;
  uint8_t fastRefreshesSinceClean_ = 0;

  // Touch hit areas (only used on builds with touch hardware).
  Rect settingsBtnRect_ = Rect(0, 0, 0, 0);
  Rect prevBtnRect_ = Rect(0, 0, 0, 0);
  Rect playBtnRect_ = Rect(0, 0, 0, 0);
  Rect nextBtnRect_ = Rect(0, 0, 0, 0);
  Rect volumeSliderRect_ = Rect(0, 0, 0, 0);
};

#endif  // CROSSMUX_CAP_MIPLAY
