#include "AirKanRemote.h"

#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN

#include <Logging.h>

#if defined(ESP_PLATFORM)

#include <Preferences.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#ifndef AIRKAN_PORT_ESP32
#define AIRKAN_PORT_ESP32 1
#endif
#include <airkan.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>

#include "AirKanKeyRouter.h"
#include "NetworkStartup.h"
#include "WifiCredentialStore.h"
#include "activities/ActivityManager.h"
#include "services/RemoteActionDispatch.h"
#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY
#include <MiPlay.h>

#include "activities/apps/miplay/MiPlayUiEvents.h"
#endif
#include "util/RemoteButtonInput.h"
#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY
#include <MiPlay.h>
#endif

namespace {

constexpr uint32_t kConnectTimeoutMs = 20000;
constexpr size_t kKeyQueueLen = 16;

airkan_t* s_handle = nullptr;
QueueHandle_t s_keyQueue = nullptr;
std::atomic<uint8_t> s_linkNote{0};
bool s_notePrevRunning = false;
bool s_notePrevLinked = false;
TaskHandle_t s_httpTask = nullptr;
TaskHandle_t s_rcTask = nullptr;
volatile bool s_httpDone = true;
volatile bool s_rcDone = true;
volatile bool s_wantStart = false;
volatile bool s_serversRunning = false;
volatile bool s_connected = false;
volatile bool s_failed = false;
uint32_t s_connectStartMs = 0;
bool s_wifiStartedByUs = false;

void onKey(airkan_t*, const airkan_event_t* ev, void*) {
  if (!ev || !s_keyQueue) return;
  int key = ev->key_code;
  // Drop key repeats cleanly when the main loop is busy.
  xQueueSend(s_keyQueue, &key, 0);
}

void onStatus(airkan_t*, airkan_status_t st, void*) {
  if (st == AIRKAN_STATUS_UP) {
    s_connected = true;
    s_failed = false;
  } else if (st == AIRKAN_STATUS_DOWN) {
    s_connected = false;
  }
}

void logCb(int lvl, const char* fmt, va_list ap, void*) {
  char buf[160];
  vsnprintf(buf, sizeof(buf), fmt, ap);
  LOG_INF("AIRK", "[sdk %d] %s", lvl, buf);
}

void httpTaskEntry(void*) {
  if (s_handle) airkan_serve_http(s_handle);
  s_httpDone = true;
  vTaskDelete(nullptr);
}

void rcTaskEntry(void*) {
  if (s_handle) airkan_serve_rc(s_handle);
  s_rcDone = true;
  vTaskDelete(nullptr);
}

bool startServersNow() {
  if (s_serversRunning || s_handle) return s_serversRunning;
  if (WiFi.status() != WL_CONNECTED) return false;
  if (!s_keyQueue) {
    s_keyQueue = xQueueCreate(kKeyQueueLen, sizeof(int));
    if (!s_keyQueue) return false;
  }

  char tvId[40] = {};
  airkan_plat_esp32_make_tvid(tvId, sizeof(tvId));

  airkan_config_t cfg = airkan_config_default();
  cfg.tv_id = tvId;
  cfg.transport = airkan_transport_esp32();
  cfg.cb.on_key = onKey;
  cfg.cb.on_status = onStatus;
  cfg.cb.log = logCb;
  cfg.cb.ctx = nullptr;

  // cfg.tv_id pointer is shallow-copied by airkan_create; use a static buffer
  // that outlives all tasks.
  static char s_persistentTvId[40];
  static char s_persistentDevId[40];
  snprintf(s_persistentTvId, sizeof(s_persistentTvId), "%s", tvId);
  snprintf(s_persistentDevId, sizeof(s_persistentDevId), "crossmux-%s", tvId);
  airkan_config_t persistentCfg = cfg;
  persistentCfg.tv_id = s_persistentTvId;
  persistentCfg.device_id = s_persistentDevId;
  s_handle = airkan_create(&persistentCfg);
  if (!s_handle) {
    LOG_ERR("AIRK", "airkan_create OOM");
    return false;
  }
  if (airkan_start(s_handle) != AIRKAN_OK) {
    LOG_ERR("AIRK", "airkan_start failed (ports busy?)");
    airkan_destroy(s_handle);
    s_handle = nullptr;
    return false;
  }

  s_httpDone = false;
  s_rcDone = false;
  if (xTaskCreatePinnedToCore(httpTaskEntry, "ak_http", 6144, nullptr, 3, &s_httpTask, 0) != pdPASS) {
    s_httpDone = true;
  }
  if (xTaskCreatePinnedToCore(rcTaskEntry, "ak_rc", 8192, nullptr, 4, &s_rcTask, 1) != pdPASS) {
    s_rcDone = true;
  }
  if (s_httpDone || s_rcDone) {
    airkan_stop(s_handle);
    for (int i = 0; i < 20 && (!s_httpDone || !s_rcDone); ++i) vTaskDelay(pdMS_TO_TICKS(50));
    if (s_httpDone && s_rcDone) airkan_destroy(s_handle);
    s_handle = nullptr;
    s_httpTask = nullptr;
    s_rcTask = nullptr;
    return false;
  }
  s_serversRunning = true;
  s_failed = false;
  LOG_INF("AIRK", "AirKan listening on %s:6095 / :6091", WiFi.localIP().toString().c_str());
  return true;
}

void stopServersNow() {
  s_wantStart = false;
  s_serversRunning = false;
  s_connected = false;
  if (!s_handle) return;

  airkan_stop(s_handle);  // clears h->running only; tasks close their own sockets
  for (int i = 0; i < 40 && (!s_httpDone || !s_rcDone); ++i) vTaskDelay(pdMS_TO_TICKS(50));
  if (s_httpDone && s_rcDone) {
    airkan_destroy(s_handle);
    s_handle = nullptr;
    s_httpTask = nullptr;
    s_rcTask = nullptr;
  } else {
    LOG_ERR("AIRK", "AirKan tasks did not exit in time; leaking handle to avoid UAF");
    s_handle = nullptr;
  }
  if (s_keyQueue) {
    xQueueReset(s_keyQueue);
  }
}

bool beginSavedStaConnect(GfxRenderer* renderer) {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (s_connectStartMs != 0 && millis() - s_connectStartMs < kConnectTimeoutMs) return true;

  if (WIFI_STORE.getCredentialCount() == 0) WIFI_STORE.loadFromFile();
  const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
  std::optional<WifiCredential> cred = WIFI_STORE.findCredential(lastSsid);
  if (!cred) {
    // Try first saved credential if no last-connected record exists.
    const auto first = WIFI_STORE.getCredentialAt(0);
    if (!first) {
      s_failed = true;
      return false;
    }
    cred = first;
  }

  if (renderer) {
    if (!NetworkStartup::setMode(*renderer, WIFI_STA)) {
      s_failed = true;
      return false;
    }
  } else {
    WiFi.mode(WIFI_STA);
  }
  WiFi.persistent(false);
  if (cred->password.empty()) {
    WiFi.begin(cred->ssid.c_str());
  } else {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  }
  s_wifiStartedByUs = true;
  s_connectStartMs = millis();
  LOG_INF("AIRK", "Connecting STA to %s for AirKan", cred->ssid.c_str());
  return true;
}

}  // namespace

namespace airkan_remote {

void begin() {
  Preferences prefs;
  if (prefs.begin("airkan", true)) {
    // Enabled preference is restored; actual network start happens on demand
    // (from UI or serial) or automatically once STA is already connected.
    const bool enabledPref = prefs.getBool("enabled", false);
    prefs.end();
    if (enabledPref && WiFi.status() == WL_CONNECTED) {
      start(nullptr);
    }
  }
}

bool enabled() {
  Preferences prefs;
  bool v = false;
  if (prefs.begin("airkan", true)) {
    // AirKan is useful out of the box on CROSSMUX_CAP_AIRKAN builds; user can turn it off in Playback settings.
    v = prefs.getBool("enabled", true);
    prefs.end();
  }
  return v;
}

bool setEnabled(const bool on, GfxRenderer* renderer) {
  Preferences prefs;
  if (prefs.begin("airkan", false)) {
    prefs.putBool("enabled", on);
    prefs.end();
  }
  if (on) {
    return start(renderer);
  }
  stop();
  return true;
}

bool start(GfxRenderer* renderer) {
  if (s_serversRunning) return true;
  s_wantStart = true;
  s_failed = false;
  if (WiFi.status() == WL_CONNECTED) {
    s_connectStartMs = 0;
    return startServersNow();
  }
  return beginSavedStaConnect(renderer);
}

void stop() {
  s_wantStart = false;
  stopServersNow();
  s_connectStartMs = 0;
}

LinkNote linkNote() { return static_cast<LinkNote>(s_linkNote.load(std::memory_order_acquire)); }
void acknowledgeLinkNote() { s_linkNote.store(0, std::memory_order_release); }

bool running() { return s_serversRunning; }
bool connected() { return s_connected && s_serversRunning && s_handle && airkan_is_controlable(s_handle); }
bool failed() { return s_failed; }

bool loop() {
  {
    const bool runNow = s_serversRunning;
    const bool linkedNow = connected();
    if (runNow != s_notePrevRunning || linkedNow != s_notePrevLinked) {
      s_notePrevRunning = runNow;
      s_notePrevLinked = linkedNow;
      s_linkNote.store(!runNow ? 0 : (linkedNow ? 2 : 1), std::memory_order_release);
    }
  }
  if (s_wantStart && !s_serversRunning) {
    if (WiFi.status() == WL_CONNECTED) {
      startServersNow();
      s_connectStartMs = 0;
    } else if (s_connectStartMs != 0 && millis() - s_connectStartMs >= kConnectTimeoutMs) {
      s_failed = true;
      s_wantStart = false;
      s_connectStartMs = 0;
      LOG_ERR("AIRK", "Wi-Fi connect timed out for AirKan");
    }
  }

  if (!s_serversRunning || !s_keyQueue) return false;
  // Context-aware routing: on the MiPlay screen AirKan drives music (prev/next
  // track, play/pause, volume, timer); in the reader it drives page turning.
  static const airkan_router::KeyOps kOps = {
#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY
      [] { miplay::prevTrack(); },
      [] { miplay::nextTrack(); },
      [] { miplay::togglePlayPause(); },
      [] { miplay::adjustVolume(5); },
      [] { miplay::adjustVolume(-5); },
      [] { miplay_ui::requestSettingsPopupFlag() = true; },
      [] { miplay_ui::requestClosePlayerFlag() = true; },
#else
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
      nullptr,
#endif
      [] { remote_action::deliver(bleturner::Action::PrevPage); },
      [] { remote_action::deliver(bleturner::Action::NextPage); },
      [] { remote_action::deliver(bleturner::Action::Confirm); },
      [] { remote_action::deliver(bleturner::Action::Back); },
      [] { remote_action::deliver(bleturner::Action::ReaderMenu); },
  };

  int key = 0;
  bool acted = false;
  int guard = 0;
  while (xQueueReceive(s_keyQueue, &key, 0) == pdTRUE && guard++ < 8) {
    acted = true;
    const auto target = activityManager.isCurrentActivityNamed("MiPlay") ? airkan_router::RouteTarget::Music
                                                                         : airkan_router::RouteTarget::Reading;
    airkan_router::routeKey(key, target, kOps);
  }
  return acted;
}

}  // namespace airkan_remote

#else  // !ESP_PLATFORM (desktop simulator UI build)

namespace airkan_remote {
namespace {
bool s_simEnabled = false;
}  // namespace
void begin() {}
bool enabled() { return s_simEnabled; }
bool setEnabled(const bool on, GfxRenderer*) {
  s_simEnabled = on;
  return true;
}
bool start(GfxRenderer*) {
  s_simEnabled = true;
  return true;
}
void stop() {}
bool running() { return s_simEnabled; }
bool connected() { return false; }
bool failed() { return false; }
bool loop() { return false; }
LinkNote linkNote() { return LinkNote::None; }
void acknowledgeLinkNote() {}
}  // namespace airkan_remote

#endif  // ESP_PLATFORM

#else   // !CROSSMUX_CAP_AIRKAN
namespace airkan_remote {
LinkNote linkNote() { return LinkNote::None; }
void acknowledgeLinkNote() {}
}  // namespace airkan_remote
#endif  // CROSSMUX_CAP_AIRKAN
