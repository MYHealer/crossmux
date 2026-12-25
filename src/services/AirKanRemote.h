#pragma once

#include <cstdint>

class GfxRenderer;

// Xiaomi AirKan background page-turn / remote control service.
// Runs the clean-room AirKan SDK on Wi-Fi TCP ports 6095 (auth) and 6091 (keys).
// Key events are queued from the network task and dispatched on the main loop
// thread through ActivityManager::remoteTurn / remoteClick, the exact same path
// as the BLE page-turner remote (never touches BLE).
namespace airkan_remote {

void begin();    // load persisted enabled flag (call once from setup)
bool enabled();  // persisted user preference

// Request start. Connects STA in the background (saved credentials or existing
// connection) and opens 6095/6091 as soon as Wi-Fi is up. Non-blocking.
bool start(GfxRenderer* renderer = nullptr);
void stop();  // stop protocol tasks; leaves Wi-Fi up for MiPlay / system

bool running();    // protocol servers bound and serving
bool connected();  // phone finished version handshake and can send keys
bool failed();     // Wi-Fi association failed/timed out

// Persisted toggle used by the UI row. Persists `on` and starts/stops service.
bool setEnabled(bool on, GfxRenderer* renderer = nullptr);

// Call from the Arduino main loop. Returns true when a key action was delivered
// this tick (so the caller can refresh the auto-sleep inactivity timer).
bool loop();

// Transient status-bar note mirroring bleturner::linkNote ("read once; next page
// turn returns the title slot to chapter/book title"). Never causes periodic redraws.
enum class LinkNote : uint8_t { None = 0, Listening = 1, Linked = 2 };
LinkNote linkNote();
void acknowledgeLinkNote();

}  // namespace airkan_remote
