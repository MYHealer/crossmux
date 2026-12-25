#pragma once

// Main-loop-only coordination flags shared between MiPlayActivity and the
// MiPlay cast auto-open / auto-exit watcher in main.cpp (plus AirKan key callbacks
// which run on the main loop inside airkan_remote::loop()).
namespace miplay_ui {

inline bool& suppressAutoOpenFlag() {
  static bool v = false;
  return v;
}

inline bool& autoPushedFlag() {
  static bool v = false;
  return v;
}

inline bool& requestSettingsPopupFlag() {
  static bool v = false;
  return v;
}

inline bool& requestClosePlayerFlag() {
  static bool v = false;
  return v;
}

}  // namespace miplay_ui
