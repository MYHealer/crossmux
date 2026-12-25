#pragma once

#include <airkan_keymap.h>

// Context-aware AirKan key routing (pure header so host g++ unit tests can run it):
//   - On the MiPlay music screen: remote keys control music playback.
//   - Anywhere else (especially the reading screen): remote keys keep driving
//     reading/navigation through the shared remote-action dispatcher, so using
//     AirKan never steals page turns while you are reading a book.
namespace airkan_router {

enum class RouteTarget { Music, Reading };

struct KeyOps {
  // Music-screen actions
  void (*prevTrack)();
  void (*nextTrack)();
  void (*playPause)();
  void (*volUp)();
  void (*volDown)();
  void (*settingsPopup)();
  void (*closeMusicToPrevious)();

  // Non-music (reading / general UI) actions via remote_action::deliver
  void (*prevPage)();
  void (*nextPage)();
  void (*confirm)();
  void (*back)();
  void (*readerMenu)();
};

inline void routeKey(const int key, const RouteTarget target, const KeyOps& ops) {
  if (target == RouteTarget::Music) {
    switch (key) {
      case AIRKAN_KEY_UP:
      case AIRKAN_KEY_LEFT:
        if (ops.prevTrack) ops.prevTrack();
        break;
      case AIRKAN_KEY_DOWN:
      case AIRKAN_KEY_RIGHT:
        if (ops.nextTrack) ops.nextTrack();
        break;
      case AIRKAN_KEY_DPAD_CENTER:
      case AIRKAN_KEY_ENTER:
        if (ops.playPause) ops.playPause();
        break;
      case AIRKAN_KEY_VOL_UP:
        if (ops.volUp) ops.volUp();
        break;
      case AIRKAN_KEY_VOL_DOWN:
        if (ops.volDown) ops.volDown();
        break;
      case AIRKAN_KEY_MENU:
        if (ops.settingsPopup) ops.settingsPopup();
        break;
      case AIRKAN_KEY_POWER:
        if (ops.closeMusicToPrevious) ops.closeMusicToPrevious();
        break;
      default:
        break;
    }
    return;
  }

  // Reading interface: D-pad and volume rocker both turn pages; OK confirms;
  // MENU opens the reader menu; POWER acts as safe Back.
  switch (key) {
    case AIRKAN_KEY_UP:
    case AIRKAN_KEY_LEFT:
    case AIRKAN_KEY_VOL_UP:
      if (ops.prevPage) ops.prevPage();
      break;
    case AIRKAN_KEY_DOWN:
    case AIRKAN_KEY_RIGHT:
    case AIRKAN_KEY_VOL_DOWN:
      if (ops.nextPage) ops.nextPage();
      break;
    case AIRKAN_KEY_DPAD_CENTER:
    case AIRKAN_KEY_ENTER:
      if (ops.confirm) ops.confirm();
      break;
    case AIRKAN_KEY_MENU:
      if (ops.readerMenu) ops.readerMenu();
      break;
    case AIRKAN_KEY_POWER:
      if (ops.back) ops.back();
      break;
    default:
      break;
  }
}

}  // namespace airkan_router
