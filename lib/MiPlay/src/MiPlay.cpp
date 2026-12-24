#include "MiPlay.h"
#include "MiPlayInternal.h"
#include "MiPlayControlGuard.h"
#include <cstdio>
#include <cstdlib>

#include <Arduino.h>
#include <string.h>

static miplay_ctrl::TrackSkipDebouncer s_trackSkipDebouncer;
static uint32_t s_sleepTimerDeadlineMs = 0;
static uint16_t s_sleepTimerMinutes = 0;

namespace miplay {
void setSleepTimerMinutes(const int minutes) {
  if (minutes <= 0) {
    s_sleepTimerDeadlineMs = 0;
    s_sleepTimerMinutes = 0;
    return;
  }
  s_sleepTimerMinutes = static_cast<uint16_t>(minutes > 600 ? 600 : minutes);
  s_sleepTimerDeadlineMs = millis() + static_cast<uint32_t>(s_sleepTimerMinutes) * 60000UL;
}

int sleepTimerMinutes() { return s_sleepTimerMinutes; }

uint32_t sleepTimerRemainingSec() {
  if (s_sleepTimerDeadlineMs == 0 || s_sleepTimerMinutes == 0) return 0;
  const int32_t remMs = static_cast<int32_t>(s_sleepTimerDeadlineMs - millis());
  return remMs > 0 ? static_cast<uint32_t>((remMs + 999) / 1000) : 0;
}

namespace {
void checkSleepTimerDue() {
  if (s_sleepTimerDeadlineMs == 0) return;
  if (static_cast<int32_t>(millis() - s_sleepTimerDeadlineMs) >= 0) {
    s_sleepTimerDeadlineMs = 0;
    s_sleepTimerMinutes = 0;
    // Only pause when currently playing: togglePlayPause() is never used as a resume.
    if (snapshot().state == PlayState::Playing) togglePlayPause();
  }
}
}  // namespace
}  // namespace miplay

#if defined(ESP_PLATFORM)

#include <Arduino.h>
#include <HalAudioOutput.h>
#include <Logging.h>
#include <Preferences.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_heap_caps.h>

#include <atomic>

namespace miplay::shared {

Snapshot snap;
SemaphoreHandle_t stateMutex = nullptr;
std::atomic<bool> running{false};
std::atomic<bool> mediaActive{false};
std::atomic<bool> audioPaused{false};
std::atomic<uint32_t> streamKeyGen{0};

portMUX_TYPE keySpin = portMUX_INITIALIZER_UNLOCKED;
uint8_t streamKey[16] = {};
uint8_t streamIv[16] = {};
bool hasStreamKey = false;
char mirrorAuthKey[17] = {};
bool hasMirrorAuthKey = false;

void lockState() {
  if (!stateMutex) stateMutex = xSemaphoreCreateMutex();
  if (stateMutex) xSemaphoreTake(stateMutex, portMAX_DELAY);
}

void unlockState() {
  if (stateMutex) xSemaphoreGive(stateMutex);
}

void saveVolumePref(uint32_t percent) {
  Preferences prefs;
  if (prefs.begin("miplay", false)) {
    prefs.putUChar("vol", static_cast<uint8_t>(percent > 100 ? 100 : percent));
    prefs.end();
  }
}

void setPlayState(const PlayState st) {
  lockState();
  snap.state = st;
  shared::audioPaused.store(st != PlayState::Playing, std::memory_order_release);
  unlockState();
  if (st != PlayState::Playing) shared::ringClear();
}

void resetPositionHint() {}

}  // namespace miplay::shared

namespace miplay {
namespace {

constexpr size_t kPcmRingBytes = 96 * 1024;  // 3 s of 16 kHz mono s16
uint8_t* s_ring = nullptr;
size_t s_ringHead = 0;
size_t s_ringTail = 0;
size_t s_ringCount = 0;
SemaphoreHandle_t s_ringMutex = nullptr;
std::atomic<bool> s_pcmStop{true};
bool s_pcmRunning = false;
uint32_t s_pcmNextRetryMs = 0;
uint32_t s_lastPosTickMs = 0;
uint32_t s_lastWifiUiMs = 0;

void ensureRing() {
  if (!s_ring) {
    s_ring = static_cast<uint8_t*>(heap_caps_malloc(kPcmRingBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_ring) s_ring = static_cast<uint8_t*>(malloc(kPcmRingBytes));
  }
  if (!s_ringMutex) s_ringMutex = xSemaphoreCreateMutex();
}

int pcmReadCb(uint8_t* dst, size_t length) {
  if (s_pcmStop.load(std::memory_order_acquire)) return -1;
  if (length == 0) return 0;
  if (!dst) return -1;

  bool fillSilence = shared::audioPaused.load(std::memory_order_acquire) || !s_ring;
  if (!fillSilence && s_ringMutex && xSemaphoreTake(s_ringMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
    size_t n = s_ringCount < length ? s_ringCount : length;
    n -= n % 2;
    for (size_t i = 0; i < n; ++i) {
      dst[i] = s_ring[s_ringTail];
      s_ringTail = (s_ringTail + 1) % kPcmRingBytes;
    }
    s_ringCount -= n;
    if (n < length) memset(dst + n, 0, length - n);
    xSemaphoreGive(s_ringMutex);
    return static_cast<int>(length);
  }

  memset(dst, 0, length);
  return static_cast<int>(length);
}

bool pcmSeekCb(size_t) { return false; }

bool startPcmOutput() {
  if (s_pcmRunning) return true;
  ensureRing();
  if (!s_ring) return false;
  shared::ringClear();
  s_pcmStop.store(false, std::memory_order_release);
#if CROSSPOINT_CAP_SOUND_FEEDBACK
  HalAudioOutput::setMusicActive(true);
  uint8_t vol = 50;
  shared::lockState();
  vol = static_cast<uint8_t>(shared::snap.volume);
  shared::unlockState();
  if (HalAudioOutput::playPcm(pcmReadCb, pcmSeekCb, 16000, 1, vol)) {
    s_pcmRunning = true;
    LOG_INF("MIPLAY", "PCM output started: 16 kHz mono -> ES8311");
    return true;
  }
  HalAudioOutput::setMusicActive(false);
#else
  s_pcmStop.store(true, std::memory_order_release);
#endif
  s_pcmNextRetryMs = millis() + 3000;
  return false;
}

void stopPcmOutput() {
  if (!s_pcmRunning) {
#if CROSSPOINT_CAP_SOUND_FEEDBACK
    HalAudioOutput::setMusicActive(false);
#endif
    return;
  }
  s_pcmStop.store(true, std::memory_order_release);
  s_pcmRunning = false;
#if CROSSPOINT_CAP_SOUND_FEEDBACK
  HalAudioOutput::shutdown();
  HalAudioOutput::setMusicActive(false);
#endif
  shared::ringClear();
  LOG_INF("MIPLAY", "PCM output stopped");
}

}  // namespace

void shared::ringWrite(const int16_t* samples, size_t count) {
  if (!samples || count == 0) return;
  ensureRing();
  if (!s_ring || !s_ringMutex || xSemaphoreTake(s_ringMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  for (size_t i = 0; i < count; ++i) {
    if (s_ringCount + 2 > kPcmRingBytes) break;  // full: drop tail samples
    const uint16_t v = static_cast<uint16_t>(samples[i]);
    s_ring[s_ringHead] = static_cast<uint8_t>(v & 0xFF);
    s_ringHead = (s_ringHead + 1) % kPcmRingBytes;
    s_ring[s_ringHead] = static_cast<uint8_t>((v >> 8) & 0xFF);
    s_ringHead = (s_ringHead + 1) % kPcmRingBytes;
    s_ringCount += 2;
  }
  xSemaphoreGive(s_ringMutex);
}

void shared::ringClear() {
  if (!s_ringMutex) return;
  if (xSemaphoreTake(s_ringMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
    s_ringHead = s_ringTail = s_ringCount = 0;
    xSemaphoreGive(s_ringMutex);
  }
}

bool start() {
  if (shared::running.load()) return true;
  if (WiFi.status() != WL_CONNECTED) {
    LOG_ERR("MIPLAY", "MiPlay start refused: Wi-Fi STA not connected");
    return false;
  }

  shared::lockState();
  memset(shared::snap.title, 0, sizeof(shared::snap.title));
  memset(shared::snap.artist, 0, sizeof(shared::snap.artist));
  memset(shared::snap.album, 0, sizeof(shared::snap.album));
  shared::snap.coverUrl[0] = '\0';
  shared::snap.coverRev++;
  shared::snap.positionMs = 0;
  shared::snap.durationMs = 0;
  shared::snap.state = PlayState::Stopped;
  shared::snap.authenticated = false;
  shared::snap.connected = false;
  shared::snap.mediaActive = false;
  shared::snap.ip[0] = '\0';
  shared::snap.ssid[0] = '\0';

  Preferences prefs;
  uint32_t vol = 50;
  if (prefs.begin("miplay", true)) {
    vol = prefs.getUChar("vol", 50);
    prefs.end();
  }
  shared::snap.volume = vol > 100 ? 100 : vol;
  const String ipStr = WiFi.localIP().toString();
  snprintf(shared::snap.ip, sizeof(shared::snap.ip), "%s", ipStr.c_str());
  const String ssid = WiFi.SSID();
  snprintf(shared::snap.ssid, sizeof(shared::snap.ssid), "%.32s", ssid.c_str());
  shared::unlockState();

  shared::audioPaused.store(false, std::memory_order_release);
  shared::mediaActive.store(false, std::memory_order_release);
  s_pcmRunning = false;
  s_pcmStop.store(true, std::memory_order_release);
  s_pcmNextRetryMs = 0;

  shared::running.store(true, std::memory_order_release);
  if (!net::start()) {
    shared::running.store(false, std::memory_order_release);
    LOG_ERR("MIPLAY", "MiPlay network stack failed to start");
    return false;
  }
  s_lastPosTickMs = millis();
  LOG_INF("MIPLAY", "MiPlay receiver started on %s", ipStr.c_str());
  return true;
}

void stop() {
  setSleepTimerMinutes(0);
  if (!shared::running.load()) return;
  shared::running.store(false, std::memory_order_release);
  net::stop();
  stopPcmOutput();
  shared::mediaActive.store(false, std::memory_order_release);
  shared::audioPaused.store(false, std::memory_order_release);

  shared::lockState();
  shared::snap.running = false;
  shared::snap.connected = false;
  shared::snap.authenticated = false;
  shared::snap.mediaActive = false;
  shared::snap.state = PlayState::Stopped;
  shared::snap.positionMs = 0;
  shared::unlockState();
  LOG_INF("MIPLAY", "MiPlay receiver stopped");
}

bool running() { return shared::running.load(std::memory_order_acquire); }

bool isPlaying() {
  if (!shared::running.load(std::memory_order_acquire)) return false;
  shared::lockState();
  const bool playing = (shared::snap.state == PlayState::Playing && !shared::audioPaused.load(std::memory_order_acquire));
  shared::unlockState();
  return playing;
}

void loop() {
  checkSleepTimerDue();
  if (!shared::running.load(std::memory_order_acquire)) return;

  const uint32_t now = millis();
  if (!s_pcmRunning && now >= s_pcmNextRetryMs) {
    startPcmOutput();
  }

  static uint8_t s_lastAppliedVolume = 0xFF;
  uint32_t volNow = 50;
  shared::lockState();
  shared::snap.running = true;
  shared::snap.wifiConnected = (WiFi.status() == WL_CONNECTED);
  volNow = shared::snap.volume;
  if (now - s_lastPosTickMs >= 500) {
    const uint32_t delta = now - s_lastPosTickMs;
    s_lastPosTickMs = now;
    if (shared::snap.state == PlayState::Playing && !shared::audioPaused.load(std::memory_order_acquire)) {
      shared::snap.positionMs += delta;
      if (shared::snap.durationMs > 0 && shared::snap.positionMs > shared::snap.durationMs) {
        shared::snap.positionMs = shared::snap.durationMs;
      }
    }
  }
  if (now - s_lastWifiUiMs >= 2000) {
    s_lastWifiUiMs = now;
    const String ipStr = WiFi.localIP().toString();
    snprintf(shared::snap.ip, sizeof(shared::snap.ip), "%s", ipStr.c_str());
    const String ssid = WiFi.SSID();
    snprintf(shared::snap.ssid, sizeof(shared::snap.ssid), "%.32s", ssid.c_str());
    if (WiFi.status() != WL_CONNECTED) shared::snap.connected = false;
  }
  shared::unlockState();

  // Sync phone-initiated SetVolume to the ES8311 codec on the main thread (I2C).
  if (s_lastAppliedVolume == 0xFF || volNow != s_lastAppliedVolume) {
    s_lastAppliedVolume = static_cast<uint8_t>(volNow > 100 ? 100 : volNow);
#if CROSSPOINT_CAP_SOUND_FEEDBACK
    HalAudioOutput::setVolume(s_lastAppliedVolume);
#endif
  }

  net::loop();
}

Snapshot snapshot() {
  shared::lockState();
  Snapshot copy = shared::snap;
  shared::unlockState();
  copy.running = shared::running.load();
  copy.mediaActive = shared::mediaActive.load();
  return copy;
}

void togglePlayPause() {
  shared::lockState();
  const PlayState cur = shared::snap.state;
  const bool authenticated = shared::snap.connected;
  shared::unlockState();
  if (!running()) return;
  const bool toPause = (cur == PlayState::Playing);
  if (authenticated) net::enqueueReceiverControl(toPause ? "pause" : "resume", 0);
  shared::setPlayState(toPause ? PlayState::Paused : PlayState::Playing);
}

void nextTrack() {
  if (!running() || !s_trackSkipDebouncer.accept(1, millis())) return;
  shared::lockState();
  shared::snap.positionMs = 0;  // immediate progress-bar reset while phone track event arrives async
  shared::unlockState();
  net::enqueueReceiverControl("next", 0);
}

void prevTrack() {
  if (!running() || !s_trackSkipDebouncer.accept(-1, millis())) return;
  shared::lockState();
  shared::snap.positionMs = 0;
  shared::unlockState();
  net::enqueueReceiverControl("prev", 0);
}

void setVolume(int percent) {
  int v = percent;
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  const uint32_t next = static_cast<uint32_t>(v);
  shared::lockState();
  shared::snap.volume = next;
  shared::unlockState();

  shared::saveVolumePref(next);
#if CROSSPOINT_CAP_SOUND_FEEDBACK
  HalAudioOutput::setVolume(static_cast<uint8_t>(next));
#endif
  if (running()) net::enqueueReceiverControl("volume", next);
}

void adjustVolume(const int delta) {
  shared::lockState();
  const int cur = static_cast<int>(shared::snap.volume);
  shared::unlockState();
  setVolume(cur + delta);
}


}  // namespace miplay

#else  // !ESP_PLATFORM
// desktop simulator stub with demo media for UI checks
namespace miplay {

namespace {
Snapshot s_demo;
bool s_demoRunning = false;
uint32_t s_lastTick = 0;
uint8_t s_trackIdx = 0;

const struct {
  const char* title;
  const char* artist;
  const char* album;
  uint32_t durationSec;
} kDemoTracks[] = {
    {"Sunny Day", "Jay Chou", "Ye Hui Mei", 269},
    {"Ideal", "Zhao Lei", "Jim Restaurant", 265},
};
}  // namespace

bool start() {
  s_demoRunning = true;
  s_demo.running = true;
  s_demo.wifiConnected = true;
  s_demo.authenticated = true;
  s_demo.connected = true;
  s_demo.mediaActive = true;
  s_demo.audioPaused = false;
  s_demo.state = PlayState::Playing;
  s_demo.volume = 60;
  s_demo.positionMs = 73000;
  s_demo.durationMs = kDemoTracks[s_trackIdx].durationSec * 1000;
  snprintf(s_demo.title, sizeof(s_demo.title), "%s", kDemoTracks[s_trackIdx].title);
  snprintf(s_demo.artist, sizeof(s_demo.artist), "%s", kDemoTracks[s_trackIdx].artist);
  snprintf(s_demo.album, sizeof(s_demo.album), "%s", kDemoTracks[s_trackIdx].album);
  snprintf(s_demo.ssid, sizeof(s_demo.ssid), "CrossMux-Sim");
  snprintf(s_demo.ip, sizeof(s_demo.ip), "192.168.1.108");
  s_lastTick = 0;
  return true;
}

void stop() {
  setSleepTimerMinutes(0);
  s_demoRunning = false;
  s_demo.running = false;
  s_demo.connected = false;
  s_demo.state = PlayState::Stopped;
}

bool running() { return s_demoRunning; }
bool isPlaying() { return s_demoRunning && s_demo.state == PlayState::Playing; }

void simSetCastActive(bool active) {
  if (active) {
    if (!s_demoRunning) start();
    s_demoRunning = true;
    s_demo.running = true;
    s_demo.connected = true;
    s_demo.authenticated = true;
    s_demo.mediaActive = true;
    s_demo.audioPaused = false;
    s_demo.state = PlayState::Playing;
    s_lastTick = 0;
  } else {
    // Phone ended casting: session and stream drop, receiver stays available.
    s_demo.connected = false;
    s_demo.authenticated = false;
    s_demo.mediaActive = false;
    s_demo.audioPaused = false;
    s_demo.state = PlayState::Stopped;
    s_demo.positionMs = 0;
  }
}

void loop() {
  checkSleepTimerDue();
  // Simulator-only external cast command file (used by automated switch tests).
  static const char* castCmdPath = std::getenv("CROSSPOINT_SIM_CAST_FILE");
  if (castCmdPath && *castCmdPath) {
    static uint32_t lastPollMs = 0;
    const uint32_t nowMs = millis();
    if (nowMs - lastPollMs >= 100) {
      lastPollMs = nowMs;
      if (FILE* f = fopen(castCmdPath, "r")) {
        char buf[32] = {};
        const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        remove(castCmdPath);
        if (n > 0 && strstr(buf, "start") != nullptr) simSetCastActive(true);
        else if (n > 0 && strstr(buf, "stop") != nullptr) simSetCastActive(false);
      }
    }
  }
  if (!s_demoRunning) return;
  const uint32_t now = millis();
  if (s_lastTick != 0 && s_demo.state == PlayState::Playing) {
    s_demo.positionMs += (now - s_lastTick);
    if (s_demo.positionMs > s_demo.durationMs) s_demo.positionMs = s_demo.durationMs;
  }
  s_lastTick = now;
}

Snapshot snapshot() {
  s_demo.running = s_demoRunning;
  return s_demo;
}

void togglePlayPause() {
  if (!s_demoRunning) return;
  s_demo.state = (s_demo.state == PlayState::Playing) ? PlayState::Paused : PlayState::Playing;
  s_demo.audioPaused = (s_demo.state != PlayState::Playing);
}

void nextTrack() {
  if (!s_demoRunning || !s_trackSkipDebouncer.accept(1, millis())) return;
  s_trackIdx = (s_trackIdx + 1) % 2;
  s_demo.positionMs = 0;
  s_demo.durationMs = kDemoTracks[s_trackIdx].durationSec * 1000;
  snprintf(s_demo.title, sizeof(s_demo.title), "%s", kDemoTracks[s_trackIdx].title);
  snprintf(s_demo.artist, sizeof(s_demo.artist), "%s", kDemoTracks[s_trackIdx].artist);
  snprintf(s_demo.album, sizeof(s_demo.album), "%s", kDemoTracks[s_trackIdx].album);
}

void prevTrack() {
  if (!s_demoRunning || !s_trackSkipDebouncer.accept(-1, millis())) return;
  s_trackIdx = (s_trackIdx + 1) % 2;
  s_demo.positionMs = 0;
  s_demo.durationMs = kDemoTracks[s_trackIdx].durationSec * 1000;
  snprintf(s_demo.title, sizeof(s_demo.title), "%s", kDemoTracks[s_trackIdx].title);
  snprintf(s_demo.artist, sizeof(s_demo.artist), "%s", kDemoTracks[s_trackIdx].artist);
  snprintf(s_demo.album, sizeof(s_demo.album), "%s", kDemoTracks[s_trackIdx].album);
}

void setVolume(int percent) {
  int v = percent;
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  s_demo.volume = static_cast<uint32_t>(v);
}

void adjustVolume(const int delta) {
  int v = static_cast<int>(s_demo.volume) + delta;
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  s_demo.volume = static_cast<uint32_t>(v);
}

}  // namespace miplay

#endif  // ESP_PLATFORM
