// SPDX-License-Identifier: Apache-2.0
// Ported from https://github.com/flowflic/ThingsOS
//   native/include/thingsos/refresh_policy.h (Apache-2.0)
// Pure e-paper refresh-cadence predicates: keep periodic white maintenance
// from flashing inside fast-input bursts, and protect the frames right after
// a clean so the panel settles before the next differential turn.
#pragma once

#include <cstdint>

namespace ReaderRefreshPolicy {

// A due clean must never be consumed by an intermediate DU frame.
inline constexpr bool periodic(bool intermediate, unsigned mode, unsigned frames, unsigned every) {
  return !intermediate && (mode == 2 || frames + 1 >= every);
}

// On-screen keyboards/rapid editors drive one DU frame per keystroke; timing a
// GC16 clean against those frames puts a full-screen flash inside a typing run.
inline constexpr bool periodicClean(bool keyboard, unsigned mode, unsigned frames, unsigned every) {
  return !keyboard && periodic(false, mode, frames, every);
}

// Give the panel a two-frame settling window after a clean before the next
// balanced wave; the final page still keeps its cleanup budget.
inline constexpr bool waveBudget(unsigned mode, unsigned frames, unsigned every) {
  return mode == 0 && (frames + 2 < every || frames + 1 >= every);
}

// UI navigation should use reader-style full-pixel white maintenance rather
// than narrow status/control flashes; fast mode stays monochrome DU.
inline constexpr bool uiLowFlash(bool reader, unsigned keyboard, bool status, bool clean, unsigned mode,
                                 bool textReady) {
  return !reader && keyboard == 0 && !status && !clean && (mode == 1 || (mode == 0 && textReady));
}

// Balanced UI frames use the same corrected table as an ordinary reader turn:
// unchanged black icons and labels otherwise hold and come back unevenly inked.
inline constexpr bool uiCorrected(unsigned mode, bool ready) { return mode == 0 && ready; }

// Software-white pixels can retain physical marks from a prior page.
inline constexpr bool fullScope(bool clean, bool transition) { return clean || transition; }

}  // namespace ReaderRefreshPolicy
