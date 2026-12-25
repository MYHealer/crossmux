#pragma once

// Shared MiPlay receiver switch logic for the Apps grid toggle and the player
// settings popup. The receiver needs Wi-Fi STA; when it is not up yet we start
// the association asynchronously with the last saved credential and let the
// calling activity poll pumpReceiverSwitch() from loop() until it connects.
//
// Without the CROSSMUX_CAP_MIPLAY capability the header compiles to no-ops so
// environments whose SDK lacks the MiPlay dependencies (mbedtls etc.) never
// pull in lib/MiPlay.

#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY

#include <GfxRenderer.h>
#include <Logging.h>
#include <MiPlay.h>
#include <WiFi.h>

#include "NetworkStartup.h"
#include "WifiCredentialStore.h"
#include "services/AirKanRemote.h"

#if defined(CROSSMUX_CAP_MISHARE) && CROSSMUX_CAP_MISHARE
#include <MiShare.h>
#endif

namespace receiver_switch {

enum class PumpState : uint8_t {
  Idle,          // nothing pending
  AwaitingWifi,  // STA association in progress
};

inline PumpState s_pumpState = PumpState::Idle;
inline unsigned long s_pumpStartMs = 0;
inline bool s_startedDuringWait = false;

inline PumpState pumpState() { return s_pumpState; }

// True once the receiver came up after an async wait (call once; clears itself).
inline bool receiverStartedDuringWait() {
  const bool started = s_startedDuringWait;
  s_startedDuringWait = false;
  return started;
}

// Kick off an async Wi-Fi association with the last saved credential.
// Returns false when no credential is available.
inline bool beginWifiAssociation(GfxRenderer& renderer) {
  WIFI_STORE.loadFromFile();
  const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
  std::optional<WifiCredential> cred = lastSsid.empty() ? std::nullopt : WIFI_STORE.findCredential(lastSsid);
  if (!cred) cred = WIFI_STORE.getCredentialAt(0);
  if (!cred) return false;
  if (!NetworkStartup::setMode(renderer, WIFI_STA)) return false;
  WiFi.persistent(false);
  if (cred->password.empty()) {
    WiFi.begin(cred->ssid.c_str());
  } else {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  }
  s_pumpState = PumpState::AwaitingWifi;
  s_pumpStartMs = millis();
  LOG_INF("MPSW", "Receiver switch: associating STA to %s", cred->ssid.c_str());
  return true;
}

// Poll from loop() while pumpState() == AwaitingWifi. Connects the receiver on
// success and settles back to Idle (after a timeout) on failure.
inline void pumpReceiverSwitch() {
  if (s_pumpState != PumpState::AwaitingWifi) return;
  if (WiFi.status() == WL_CONNECTED) {
    s_pumpState = PumpState::Idle;
    if (miplay::start()) {
      LOG_INF("MPSW", "Receiver started after Wi-Fi association");
      s_startedDuringWait = true;
    }
    return;
  }
  if (millis() - s_pumpStartMs > 20000UL) {
    LOG_INF("MPSW", "Wi-Fi association timed out; receiver stays off");
    WiFi.disconnect(false);
    s_pumpState = PumpState::Idle;
  }
}

// Toggle the receiver. Returns true when the receiver is (now) running.
// Handles the MiShare conflict and the async Wi-Fi path.
inline bool toggleReceiver(GfxRenderer& renderer) {
#if defined(CROSSMUX_CAP_MISHARE) && CROSSMUX_CAP_MISHARE
  if (!miplay::running() && mishare::active()) return false;  // radio busy with MiShare
#endif
  if (miplay::running()) {
    miplay::stop();
    return false;
  }
#if defined(ESP_PLATFORM)
  if (WiFi.status() == WL_CONNECTED) return miplay::start();
  beginWifiAssociation(renderer);  // async: pumpReceiverSwitch() finishes the start
  return false;
#else
  miplay::start();
  return true;
#endif
}

inline bool airkanOn() {
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
  return airkan_remote::enabled();
#else
  return false;
#endif
}

}  // namespace receiver_switch

#else  // !CROSSMUX_CAP_MIPLAY: no-op stubs

namespace receiver_switch {

enum class PumpState : uint8_t { Idle, AwaitingWifi };

inline PumpState pumpState() { return PumpState::Idle; }
inline bool receiverStartedDuringWait() { return false; }
inline bool toggleReceiver(GfxRenderer&) { return false; }
inline bool airkanOn() { return false; }
inline void pumpReceiverSwitch() {}

}  // namespace receiver_switch

#endif  // CROSSMUX_CAP_MIPLAY
