#pragma once

#include <cstdint>

// Optional CrossMux capability (enabled only by CROSSMUX_CAP_MISHARE builds).
// Port of the HyperOS MiShare PC-mode receiver from Kingtous/esp32-multidrop:
//   BLE manufacturer-data discovery (0x038f) -> AES-derived phone hotspot
//   password -> HTTPS GET/POST on port 9999 -> staged save on SD /MultiDrop.
// UI entry: File Transfer -> MiShare Book Transfer (serial: "CMD:MISHARE").
// Received books are saved directly to the SD root.
namespace mishare {

void begin();   // create the offer queue; call once after Storage + BLE are ready
bool start();   // stop the BLE page-turner radio and start discovery; false if busy
void stop();    // stop discovery and any active receive
bool active();  // true while discovery or a receive is running
void loop();    // poll incoming offers; non-blocking, call from main loop()

}  // namespace mishare
