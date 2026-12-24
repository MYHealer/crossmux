#pragma once

#include <stdint.h>

// Xiaomi MiPlay (HyperOS 妙享音频) network audio receiver.
//
// Ported from MYHealer/esp-miply-1.85touch (components/miplay/miplay.c) with a
// CrossMux audio backend: decrypted TS -> PES AES-128-CBC -> Helix AAC -> mono
// resampled to 16 kHz 16-bit PCM -> HalAudioOutput (ES8311 + NS4150B).
//
// Hardware note: the Waveshare 3.97 ES8311 codec is clocked with external MCLK
// fixed for 16 kHz PCM, so CrossMux's AudioManager rejects other sample rates.
// Incoming 44.1/48 kHz AAC is downmixed to mono and resampled to 16 kHz.
namespace miplay {

enum class PlayState : uint8_t { Stopped = 0, Playing = 2, Paused = 3 };

struct Snapshot {
  bool running = false;
  bool wifiConnected = false;
  bool authenticated = false;
  bool connected = false;       // phone control session established
  bool mediaActive = false;     // RTP/TS media stream active
  bool audioPaused = false;     // local audio muted/paused
  PlayState state = PlayState::Stopped;
  uint32_t volume = 50;         // 0..100 (phone-visible volume)
  uint64_t positionMs = 0;
  uint32_t durationMs = 0;
  char title[128] = {};
  char artist[128] = {};
  char album[128] = {};
  char coverUrl[640] = {};      // http(s) album art URL (data: URIs filtered out)
  uint32_t coverRev = 0;        // bumped whenever coverUrl changes
  char ssid[33] = {};
  char ip[24] = {};
};

// Requires STA Wi-Fi already connected on hardware (caller handles Wi-Fi UI).
bool start();
void stop();
bool running();
bool isPlaying();  // connected and Playing: prevents auto deep sleep

// Call from Arduino main loop (position projection, PCM output lifecycle).
void loop();

Snapshot snapshot();

// Reverse controls sent to the phone (0x0022 NOTIFY TLV) with local projection.
void togglePlayPause();
void nextTrack();
void prevTrack();
void adjustVolume(int delta);
void setVolume(int percent);

// Music sleep timer. Checked inside miplay::loop() on the main task (works while
// listening in the background of the reader). On expiry it pauses playback (if
// playing) so miplay::isPlaying() drops and normal auto deep-sleep can resume.
// RAM-only state (never persisted to flash).
void setSleepTimerMinutes(int minutes);
int sleepTimerMinutes();            // configured duration (0 = off)
uint32_t sleepTimerRemainingSec();  // remaining seconds rounded up (0 = off/expired)

#if !defined(ESP_PLATFORM)
// Simulator-only test hook: simulate an external phone starting/ending casting.
void simSetCastActive(bool active);
#endif

}  // namespace miplay
