// Host-compiled unit tests for AirKan context routing and MiPlay track-skip debounce.
// Built with plain g++ on the CI runner (no ESP32 toolchain needed).

#include <airkan_keymap.h>
#include <assert.h>
#include <stdio.h>

#include "AirKanKeyRouter.h"
#include "MiPlayControlGuard.h"

namespace {

int counts[16] = {0};
enum Idx {
  PrevTrack = 0,
  NextTrack,
  PlayPause,
  VolUp,
  VolDown,
  SettingsPopup,
  CloseMusic,
  PrevPage,
  NextPage,
  Confirm,
  Back,
  ReaderMenu
};

void bump(Idx i) { counts[i]++; }
void fPrevTrack() { bump(PrevTrack); }
void fNextTrack() { bump(NextTrack); }
void fPlayPause() { bump(PlayPause); }
void fVolUp() { bump(VolUp); }
void fVolDown() { bump(VolDown); }
void fSettingsPopup() { bump(SettingsPopup); }
void fCloseMusic() { bump(CloseMusic); }
void fPrevPage() { bump(PrevPage); }
void fNextPage() { bump(NextPage); }
void fConfirm() { bump(Confirm); }
void fBack() { bump(Back); }
void fReaderMenu() { bump(ReaderMenu); }

void resetCounts() {
  for (int i = 0; i < 16; ++i) counts[i] = 0;
}

void expectOnly(Idx expected) {
  assert(counts[expected] == 1);
  for (int i = 0; i < 12; ++i) {
    if (i != expected) assert(counts[i] == 0);
  }
}

}  // namespace

int main() {
  airkan_router::KeyOps ops = {fPrevTrack,  fNextTrack, fPlayPause, fVolUp,   fVolDown, fSettingsPopup,
                               fCloseMusic, fPrevPage,  fNextPage,  fConfirm, fBack,    fReaderMenu};

  using T = airkan_router::RouteTarget;

  // ---- On MiPlay music screen: keys control music, never page turning ----
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_LEFT, T::Music, ops);
  expectOnly(PrevTrack);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_UP, T::Music, ops);
  expectOnly(PrevTrack);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_RIGHT, T::Music, ops);
  expectOnly(NextTrack);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_DOWN, T::Music, ops);
  expectOnly(NextTrack);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_DPAD_CENTER, T::Music, ops);
  expectOnly(PlayPause);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_ENTER, T::Music, ops);
  expectOnly(PlayPause);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_VOL_UP, T::Music, ops);
  expectOnly(VolUp);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_VOL_DOWN, T::Music, ops);
  expectOnly(VolDown);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_MENU, T::Music, ops);
  expectOnly(SettingsPopup);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_POWER, T::Music, ops);
  expectOnly(CloseMusic);

  // ---- On reading interface: keys keep driving reading, never skip tracks ----
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_LEFT, T::Reading, ops);
  expectOnly(PrevPage);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_UP, T::Reading, ops);
  expectOnly(PrevPage);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_RIGHT, T::Reading, ops);
  expectOnly(NextPage);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_DOWN, T::Reading, ops);
  expectOnly(NextPage);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_VOL_UP, T::Reading, ops);
  expectOnly(PrevPage);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_VOL_DOWN, T::Reading, ops);
  expectOnly(NextPage);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_DPAD_CENTER, T::Reading, ops);
  expectOnly(Confirm);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_MENU, T::Reading, ops);
  expectOnly(ReaderMenu);
  resetCounts();
  airkan_router::routeKey(AIRKAN_KEY_POWER, T::Reading, ops);
  expectOnly(Back);

  // ---- Track-skip debounce: suppress <250 ms bounce, keep fast deliberate taps ----
  miplay_ctrl::TrackSkipDebouncer deb;
  assert(deb.accept(1, 1000));    // next at t=1000 accepted
  assert(!deb.accept(1, 1080));   // 80 ms repeat bounce rejected
  assert(!deb.accept(1, 1190));   // 190 ms repeat rejected
  assert(deb.accept(-1, 1230));   // direction reversal to prev always accepted immediately
  assert(!deb.accept(-1, 1250));  // prev bounce rejected
  assert(deb.accept(-1, 1480));   // 250 ms later prev accepted
  assert(deb.accept(1, 1560));    // next 80 ms after prev accepted (direction change)

  printf("ALL AirKan router and track-skip debounce UNIT TESTS PASSED\n");
  return 0;
}
