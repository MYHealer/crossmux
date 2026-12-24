#pragma once

#include "services/AirKanRemote.h"

// Wi-Fi AirKan link status note in the reader's status bar title slot, following
// the exact "read once, next page turn gives the title back" discipline of
// LinkNoteTitle (BLE). draw() runs on the render task while drawing the status
// bar; repaint() runs on the main loop under a tried render lock.
struct AirKanNoteTitle {
  airkan_remote::LinkNote draw(const bool titleSlotAvailable, const airkan_remote::LinkNote now) {
    drawnInTitle = titleSlotAvailable;
    drawn = titleSlotAvailable ? now : airkan_remote::LinkNote::None;
    return drawn;
  }

  bool repaint(const airkan_remote::LinkNote now) {
    if (!drawnInTitle || now == drawn) return false;
    drawnInTitle = false;
    return true;
  }

 private:
  bool drawnInTitle = false;
  airkan_remote::LinkNote drawn = airkan_remote::LinkNote::None;
};
