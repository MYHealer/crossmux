#pragma once

#include <BlePageTurner.h>

#include "MappedInputManager.h"
#include "activities/ActivityManager.h"
#include "util/RemoteButtonInput.h"

// Single delivery point for semantic remote-control actions, shared by the
// BLE page turner (bleturner) and the Wi-Fi AirKan remote (airkan_remote).
// Centralizes reader foreground/render-lock/page-rendered gating (via
// ActivityManager::remoteTurn / remoteClick / remoteShortcut) so both remotes
// behave identically across books, menus and frontlight/reader overlays.
namespace remote_action {

inline bool deliver(const bleturner::Action action) {
  switch (action) {
    case bleturner::Action::NextPage:
      return activityManager.remoteTurn(true, false);
    case bleturner::Action::PrevPage:
      return activityManager.remoteTurn(false, false);
    case bleturner::Action::NextChapter:
      return activityManager.remoteTurn(true, true);
    case bleturner::Action::PrevChapter:
      return activityManager.remoteTurn(false, true);
    case bleturner::Action::Up:
      return activityManager.remoteClick(RemoteButton::Up);
    case bleturner::Action::Down:
      return activityManager.remoteClick(RemoteButton::Down);
    case bleturner::Action::Left:
      return activityManager.remoteClick(RemoteButton::Left);
    case bleturner::Action::Right:
      return activityManager.remoteClick(RemoteButton::Right);
    case bleturner::Action::Confirm:
      return activityManager.remoteClick(RemoteButton::Confirm);
    case bleturner::Action::Back:
      return activityManager.remoteClick(RemoteButton::Back);
    case bleturner::Action::ReaderMenu:
      return activityManager.remoteShortcut(true);
    case bleturner::Action::SaveQuote:
      return activityManager.remoteShortcut(false);
    case bleturner::Action::None:
      return false;
  }
  return false;
}

}  // namespace remote_action
