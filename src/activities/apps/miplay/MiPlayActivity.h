#pragma once

#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY

#include <cstdint>

#include <I18n.h>

#include "activities/Activity.h"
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
  static constexpr int kMenuRows = 3;

  void beginStartMiPlay();
  void activateRow(int row);
  void openWifiPicker();
  void onWifiResult(const ActivityResult& result);

  int menuRow_ = 0;
  bool wifiConnecting_ = false;
  uint32_t connectStartMs_ = 0;
  uint32_t lastRenderMs_ = 0;

  // Throttled dirty tracking so e-ink refreshes are not spammed.
  char lastTitle_[128] = {};
  char lastArtist_[128] = {};
  int lastState_ = -1;
  int lastVolume_ = -1;
  uint64_t lastPosBucket_ = UINT64_MAX;
  bool lastRunning_ = false;
  bool lastConnected_ = false;
  bool lastMediaActive_ = false;
  bool lastAirkanRunning_ = false;
  bool lastAirkanLinked_ = false;
  bool lastWifiConnected_ = false;
  bool lastConnecting_ = false;
  StrId noticeStrId_ = StrId::STR_NONE_OPT;

  Rect menuRowRect_[kMenuRows] = {};
  Rect volMinusRect_ = {};
  Rect volPlusRect_ = {};
};

#endif  // CROSSMUX_CAP_MIPLAY
