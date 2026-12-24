#pragma once

#include "MiPlay.h"

#if defined(ESP_PLATFORM)

#include <stddef.h>
#include <stdint.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <atomic>

namespace miplay::shared {

// Defined in MiPlay.cpp
extern Snapshot snap;
extern SemaphoreHandle_t stateMutex;
extern std::atomic<bool> running;
extern std::atomic<bool> mediaActive;
extern std::atomic<bool> audioPaused;
extern std::atomic<uint32_t> streamKeyGen;

void lockState();
void unlockState();
void saveVolumePref(uint32_t percent);
void setPlayState(PlayState st);       // updates state + audioPaused + snap fields
void resetPositionHint();

// PCM ring / I2S bridge (MiPlay.cpp)
void ringWrite(const int16_t* samples, size_t count);
void ringClear();

// Shared media key state (guarded by keySpin in MiPlayNet.cpp)
extern portMUX_TYPE keySpin;
extern uint8_t streamKey[16];
extern uint8_t streamIv[16];
extern bool hasStreamKey;
extern char mirrorAuthKey[17];
extern bool hasMirrorAuthKey;

}  // namespace miplay::shared

namespace miplay::net {
// Implemented in MiPlayNet.cpp (ESP32 only)
bool start();
void stop();
void loop();
bool sendReceiverControl(const char* action, uint64_t value);
// Non-blocking enqueue of a reverse-control command onto the network worker task.
void enqueueReceiverControl(const char* action, uint64_t value);
}  // namespace miplay::net

#endif  // ESP_PLATFORM
