#include "MiPlayActivity.h"

#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY

#include <Arduino.h>
#include <Bitmap.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <MiPlay.h>
#include <MiPlayTimerUi.h>
#include <WiFi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "MiPlayHalftone.h"
#include "MiPlayUiEvents.h"
#include "NetworkStartup.h"
#include "WifiCredentialStore.h"
#include "activities/ActivityManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "services/AirKanRemote.h"

#if defined(ESP_PLATFORM)
#include <JpegToBmpConverter.h>
#include <PngToBmpConverter.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "network/HttpDownloader.h"
#endif

#if defined(CROSSMUX_CAP_MISHARE) && CROSSMUX_CAP_MISHARE
#include <MiShare.h>
#endif

namespace {

constexpr uint32_t kWifiConnectTimeoutMs = 20000;
constexpr uint32_t kEinkMinRefreshIntervalMs = 900;

bool hitRect(const Rect& r, const int x, const int y) {
  return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

void formatMs(uint64_t ms, char* out, size_t cap) {
  const unsigned long totalSec = static_cast<unsigned long>(ms / 1000ULL);
  snprintf(out, cap, "%02lu:%02lu", totalSec / 60UL, totalSec % 60UL);
}

void drawCircleRing(const GfxRenderer& renderer, const int cx, const int cy, const int r, const int thickness,
                    const bool state = true) {
  if (r <= 0) return;
  renderer.drawArc(r, cx, cy, 1, 1, thickness, state);
  renderer.drawArc(r, cx, cy, -1, 1, thickness, state);
  renderer.drawArc(r, cx, cy, 1, -1, thickness, state);
  renderer.drawArc(r, cx, cy, -1, -1, thickness, state);
}

void drawFilledDisc(const GfxRenderer& renderer, const int cx, const int cy, const int r, const bool state = true) {
  if (r <= 0) return;
  renderer.drawArc(r, cx, cy, 1, 1, r, state);
  renderer.drawArc(r, cx, cy, -1, 1, r, state);
  renderer.drawArc(r, cx, cy, 1, -1, r, state);
  renderer.drawArc(r, cx, cy, -1, -1, r, state);
}

// dir = -1: left-pointing triangle with its TIP at tipX (base on right).
// dir = +1: right-pointing triangle with its TIP at tipX (base on left).
void drawTriangle(const GfxRenderer& renderer, const int tipX, const int cy, const int halfH, const int dir,
                  const bool state) {
  const int baseW = static_cast<int>(halfH * 1.2);
  for (int dy = -halfH; dy <= halfH; ++dy) {
    const int len = baseW - (std::abs(dy) * baseW) / halfH;
    if (len <= 0) continue;
    if (dir < 0) {
      renderer.fillRect(tipX + baseW - len, cy + dy, len, 1, state);
    } else {
      renderer.fillRect(tipX - len, cy + dy, len, 1, state);
    }
  }
}

#if defined(ESP_PLATFORM)
constexpr char kCoverDir[] = "/.crosspoint/miplay";
constexpr char kCoverRawPath[] = "/.crosspoint/miplay/cover.src";
constexpr char kCoverPartBmpPath[] = "/.crosspoint/miplay/cover.bmp.part";
constexpr char kCoverBmpPath[] = "/.crosspoint/miplay/cover.v2.bmp";
constexpr int kCoverPixelSize = 256;

std::atomic<bool> s_coverBusy{false};
std::atomic<uint32_t> s_coverDoneCounter{0};
char s_coverJobUrl[640] = {};
char s_coverLoadedUrl[640] = {};

bool convertDownloadedCover() {
  Storage.ensureDirectoryExists("/.crosspoint");
  Storage.ensureDirectoryExists(kCoverDir);

  uint8_t magic[4] = {0};
  {
    HalFile probe;
    if (Storage.openFileForRead("MIP", kCoverRawPath, probe)) {
      probe.read(magic, sizeof(magic));
      probe.close();
    }
  }
  const bool isJpeg = (magic[0] == 0xFF && magic[1] == 0xD8);
  const bool isPng = (magic[0] == 0x89 && magic[1] == 0x50 && magic[2] == 0x4E && magic[3] == 0x47);
  if (!isJpeg && !isPng) {
    LOG_INF("MIPLAY", "Cover not JPEG/PNG (maybe WebP); keeping static vinyl");
    return false;
  }

  if (Storage.exists(kCoverPartBmpPath)) Storage.remove(kCoverPartBmpPath);
  HalFile input;
  HalFile output;
  bool ok = false;
  if (Storage.openFileForRead("MIP", kCoverRawPath, input) && Storage.openFileForWrite("MIP", kCoverPartBmpPath, output)) {
    if (isJpeg) {
      ok = JpegToBmpConverter::jpegFileToBmpStreamWithSize(input, output, kCoverPixelSize, kCoverPixelSize);
    } else {
      ok = PngToBmpConverter::pngFileToBmpStreamWithSize(input, output, kCoverPixelSize, kCoverPixelSize);
    }
  }
  if (input.isOpen()) input.close();
  if (output.isOpen()) output.close();
  if (!ok) {
    if (Storage.exists(kCoverPartBmpPath)) Storage.remove(kCoverPartBmpPath);
    return false;
  }
  if (Storage.exists(kCoverBmpPath)) Storage.remove(kCoverBmpPath);
  return Storage.rename(kCoverPartBmpPath, kCoverBmpPath);
}

void coverFetchTaskEntry(void*) {
  char url[640] = {};
  snprintf(url, sizeof(url), "%s", s_coverJobUrl);
  LOG_INF("MIPLAY", "Fetching album cover");
  const auto err = HttpDownloader::downloadToFile(url, kCoverRawPath);
  bool ok = false;
  if (err == HttpDownloader::OK) {
    ok = convertDownloadedCover();
  } else {
    LOG_INF("MIPLAY", "Cover download failed (err=%d)", static_cast<int>(err));
  }
  if (Storage.exists(kCoverRawPath)) Storage.remove(kCoverRawPath);
  if (ok) {
    snprintf(s_coverLoadedUrl, sizeof(s_coverLoadedUrl), "%s", url);
    s_coverDoneCounter.fetch_add(1, std::memory_order_release);
  }
  s_coverBusy.store(false, std::memory_order_release);
  vTaskDelete(nullptr);
}
#endif

}  // namespace

void MiPlayActivity::onEnter() {
  Activity::onEnter();
  noticeStrId_ = StrId::STR_NONE_OPT;
  lastRenderMs_ = 0;
  lastPosBucket_ = UINT64_MAX;
  lastCoverRev_ = UINT32_MAX;
  lastAttemptedCoverRev_ = UINT32_MAX;
  lastCoverDoneSeen_ = 0;
  lastTitle_[0] = '\0';
  lastArtist_[0] = '\0';
  lastCoverUrl_[0] = '\0';
  lastState_ = -1;
  cleanRefreshPending_ = true;
  fastRefreshesSinceClean_ = 0;
  lastTimerBucket_ = UINT32_MAX;

  // Start receiver if needed; if auto-opened by an active cast it is already running
  // and beginStartMiPlay() leaves playback untouched.
  beginStartMiPlay();
  requestUpdate();
}

void MiPlayActivity::onExit() {
  // Music keeps playing in background; caller pops stack back to previous page.
  wifiConnecting_ = false;
  Activity::onExit();
}

bool MiPlayActivity::preventAutoSleep() { return miplay::isPlaying() || wifiConnecting_; }

void MiPlayActivity::beginStartMiPlay() {
  if (miplay::running()) {
    noticeStrId_ = StrId::STR_NONE_OPT;
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
    if (airkan_remote::enabled() && WiFi.status() == WL_CONNECTED) airkan_remote::start(&renderer);
#endif
    requestUpdate();
    return;
  }

#if !defined(ESP_PLATFORM)
  miplay::start();
  noticeStrId_ = StrId::STR_NONE_OPT;
  requestUpdate();
  return;
#else
#if defined(CROSSMUX_CAP_MISHARE) && CROSSMUX_CAP_MISHARE
  if (mishare::active()) {
    noticeStrId_ = StrId::STR_MIPLAY_ERR_MISHARE;
    requestUpdate();
    return;
  }
#endif

  if (WiFi.status() == WL_CONNECTED) {
    if (miplay::start()) {
      noticeStrId_ = StrId::STR_NONE_OPT;
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
      if (airkan_remote::enabled()) airkan_remote::start(&renderer);
#endif
    }
    requestUpdate();
    return;
  }

  WIFI_STORE.loadFromFile();
  const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
  std::optional<WifiCredential> cred = lastSsid.empty() ? std::nullopt : WIFI_STORE.findCredential(lastSsid);
  if (!cred) cred = WIFI_STORE.getCredentialAt(0);
  if (!cred) {
    openWifiPicker();
    return;
  }

  if (!NetworkStartup::setMode(renderer, WIFI_STA)) {
    noticeStrId_ = StrId::STR_MIPLAY_ERR_WIFI;
    requestUpdate();
    return;
  }
  WiFi.persistent(false);
  if (cred->password.empty()) {
    WiFi.begin(cred->ssid.c_str());
  } else {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  }
  wifiConnecting_ = true;
  connectStartMs_ = millis();
  noticeStrId_ = StrId::STR_NONE_OPT;
  LOG_INF("MIPLAY", "MiPlay connecting STA to %s", cred->ssid.c_str());
  requestUpdate();
#endif
}

void MiPlayActivity::openWifiPicker() {
  auto activity = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput, /*autoConnect=*/false);
  if (!activity) return;
  startActivityForResult(std::move(activity), [this](const ActivityResult& result) { onWifiResult(result); });
}

void MiPlayActivity::onWifiResult(const ActivityResult& result) {
  wifiConnecting_ = false;
  if (result.isCancelled) {
    requestUpdate();
    return;
  }
#if defined(ESP_PLATFORM)
  if (WiFi.status() == WL_CONNECTED) {
    if (miplay::start()) {
      noticeStrId_ = StrId::STR_NONE_OPT;
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
      if (airkan_remote::enabled()) airkan_remote::start(&renderer);
#endif
    }
  } else {
    noticeStrId_ = StrId::STR_MIPLAY_ERR_WIFI;
  }
#else
  miplay::start();
  noticeStrId_ = StrId::STR_NONE_OPT;
#endif
  requestUpdate();
}

void MiPlayActivity::closePlayerToPrevious() {
  // Pop back to the exact activity underneath on the stack (the reader keeps its
  // in-memory position); suppress forced re-open for the remainder of this cast.
  miplay_ui::suppressAutoOpenFlag() = true;
  miplay_ui::autoPushedFlag() = false;
  activityManager.popActivity();
}

void MiPlayActivity::toggleAirkan() {
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
  airkan_remote::setEnabled(!airkan_remote::running(), &renderer);
#endif
  requestUpdate();
}

void MiPlayActivity::toggleMiPlayReceiver() {
  if (miplay::running()) {
    miplay::stop();
    wifiConnecting_ = false;
    noticeStrId_ = StrId::STR_NONE_OPT;
  } else {
    beginStartMiPlay();
  }
  requestUpdate();
}

void MiPlayActivity::openTimerPopup() {
  optionPopup.show(StrId::STR_MIPLAY_SLEEP_TIMER, miplay::sleepTimerOptionIds(), miplay::kSleepTimerChoiceCount,
                   miplay::sleepTimerChoiceIndex(), [this](int idx) {
                     miplay::setSleepTimerMinutes(miplay::kSleepTimerChoices[idx]);
                     requestUpdate();
                   });
  requestUpdate();
}

void MiPlayActivity::openSettingsPopup() {
  std::vector<std::string> items;
  items.reserve(2);
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
  const bool akOn = airkan_remote::running();
#else
  const bool akOn = false;
#endif
  items.push_back(std::string(tr(STR_MIPLAY_RECEIVER)) + "：" + (miplay::running() ? tr(STR_MIPLAY_ON) : tr(STR_MIPLAY_OFF)));
  items.push_back(std::string(tr(STR_MIPLAY_AIRKAN)) + "：" + (akOn ? tr(STR_MIPLAY_ON) : tr(STR_MIPLAY_OFF)));
  optionPopup.show(StrId::STR_MIPLAY_SETTINGS, items, 0, [this](int idx) {
    if (idx == 0) {
      toggleMiPlayReceiver();
    } else if (idx == 1) {
      toggleAirkan();
    }
    requestUpdate();
  });
  requestUpdate();
}

void MiPlayActivity::triggerCoverFetch(const uint32_t coverRev, const char* url) {
#if defined(ESP_PLATFORM)
  if (!url || strncmp(url, "http", 4) != 0 || WiFi.status() != WL_CONNECTED) return;
  if (s_coverBusy.load(std::memory_order_acquire)) return;
  snprintf(s_coverJobUrl, sizeof(s_coverJobUrl), "%s", url);
  s_coverBusy.store(true, std::memory_order_release);
  if (xTaskCreatePinnedToCore(coverFetchTaskEntry, "miplay_cov", 12288, nullptr, 2, nullptr, 0) != pdPASS) {
    s_coverBusy.store(false, std::memory_order_release);
    return;
  }
  lastAttemptedCoverRev_ = coverRev;
#else
  (void)coverRev;
  (void)url;
#endif
}

void MiPlayActivity::loop() {
  using Button = MappedInputManager::Button;

  // Modal OptionPopup owns all input while open.
  if (optionPopup.isActive()) {
    optionPopup.handleInput(mappedInput, [this] { requestUpdate(); });
    if (!optionPopup.isActive()) {
      cleanRefreshPending_ = true;
      requestUpdate();
    }
    return;
  }

  // Remote-triggered UI actions (AirKan MENU -> timer popup, POWER -> back to book).
  if (miplay_ui::requestClosePlayerFlag()) {
    miplay_ui::requestClosePlayerFlag() = false;
    closePlayerToPrevious();
    return;
  }
  if (miplay_ui::requestTimerPopupFlag()) {
    miplay_ui::requestTimerPopupFlag() = false;
    openTimerPopup();
    return;
  }

  if (mappedInput.wasReleased(Button::Back)) {
    closePlayerToPrevious();
    return;
  }

  if (wifiConnecting_) {
#if defined(ESP_PLATFORM)
    if (WiFi.status() == WL_CONNECTED) {
      wifiConnecting_ = false;
      if (miplay::start()) {
        noticeStrId_ = StrId::STR_NONE_OPT;
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
        if (airkan_remote::enabled()) airkan_remote::start(&renderer);
#endif
      }
      requestUpdate();
    } else if (millis() - connectStartMs_ >= kWifiConnectTimeoutMs) {
      wifiConnecting_ = false;
      openWifiPicker();
      return;
    }
#else
    wifiConnecting_ = false;
#endif
  }

  bool dirty = false;

  // Physical controls: Confirm = play/pause, Left/Right = prev/next track,
  // Up/Down = volume +/- (only logical Up/Down, never OR with Page* aliases).
  // Long Confirm opens Sleep Timer picker; long Down opens Playback settings.
  if (mappedInput.wasLongPressed(Button::Confirm, 700)) {
    openTimerPopup();
    return;
  }
  if (mappedInput.wasLongPressed(Button::Down, 700)) {
    openSettingsPopup();
    return;
  }

  if (mappedInput.wasReleased(Button::Confirm)) {
    if (!miplay::running()) beginStartMiPlay();
    else miplay::togglePlayPause();
    dirty = true;
  }
  if (mappedInput.wasReleased(Button::Left)) {
    miplay::prevTrack();
    dirty = true;
    cleanRefreshPending_ = true;
  }
  if (mappedInput.wasReleased(Button::Right)) {
    miplay::nextTrack();
    dirty = true;
    cleanRefreshPending_ = true;
  }
  if (mappedInput.wasReleased(Button::Up)) {
    miplay::adjustVolume(5);
    dirty = true;
  }
  if (mappedInput.wasReleased(Button::Down)) {
    miplay::adjustVolume(-5);
    dirty = true;
  }

  int tx = 0, ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    if (hitRect(prevRect_, tx, ty)) {
      miplay::prevTrack();
      dirty = true;
      cleanRefreshPending_ = true;
    } else if (hitRect(playRect_, tx, ty)) {
      if (!miplay::running()) beginStartMiPlay();
      else miplay::togglePlayPause();
      dirty = true;
    } else if (hitRect(nextRect_, tx, ty)) {
      miplay::nextTrack();
      dirty = true;
      cleanRefreshPending_ = true;
    } else if (hitRect(volMinusRect_, tx, ty)) {
      miplay::adjustVolume(-5);
      dirty = true;
    } else if (hitRect(volPlusRect_, tx, ty)) {
      miplay::adjustVolume(5);
      dirty = true;
    } else if (hitRect(timerRect_, tx, ty)) {
      openTimerPopup();
      return;
    } else if (hitRect(settingsRect_, tx, ty)) {
      openSettingsPopup();
      return;
    } else if (hitRect(coverRect_, tx, ty)) {
      lastAttemptedCoverRev_ = UINT32_MAX;  // tap cover retries missed cover fetch
      dirty = true;
    }
  }

  const auto snap = miplay::snapshot();
  const bool akRunning = airkan_remote::running();
  const bool akLinked = airkan_remote::connected();

  if (snap.coverRev != lastAttemptedCoverRev_) {
    lastAttemptedCoverRev_ = snap.coverRev;
    if (snap.coverUrl[0] != '\0') triggerCoverFetch(snap.coverRev, snap.coverUrl);
  }
#if defined(ESP_PLATFORM)
  const uint32_t coverDone = s_coverDoneCounter.load(std::memory_order_acquire);
#else
  const uint32_t coverDone = 0;
#endif
  const bool coverUpdated = (coverDone != lastCoverDoneSeen_);

  const uint64_t posBucket = snap.positionMs / 5000ULL;
  const uint32_t timerBucket = miplay::sleepTimerDisplayBucket();
  const bool trackOrCoverChanged = strcmp(lastTitle_, snap.title) != 0 || strcmp(lastCoverUrl_, snap.coverUrl) != 0;
  const bool stateChanged =
      trackOrCoverChanged || strcmp(lastArtist_, snap.artist) != 0 || lastState_ != static_cast<int>(snap.state) ||
      lastVolume_ != static_cast<int>(snap.volume) || lastPosBucket_ != posBucket || lastRunning_ != snap.running ||
      lastConnected_ != snap.connected || lastMediaActive_ != snap.mediaActive ||
      lastAirkanRunning_ != akRunning || lastAirkanLinked_ != akLinked || lastWifiConnected_ != snap.wifiConnected ||
      lastWifiConnecting_ != wifiConnecting_ || timerBucket != lastTimerBucket_ || lastState_ < 0;

  if (dirty || stateChanged || coverUpdated) {
    const uint32_t now = millis();
    if (dirty || coverUpdated || trackOrCoverChanged || lastRenderMs_ == 0 ||
        now - lastRenderMs_ >= kEinkMinRefreshIntervalMs) {
      lastRenderMs_ = now;
      if (trackOrCoverChanged || coverUpdated || (snap.running && !lastRunning_)) cleanRefreshPending_ = true;
      lastTimerBucket_ = timerBucket;
      snprintf(lastTitle_, sizeof(lastTitle_), "%s", snap.title);
      snprintf(lastArtist_, sizeof(lastArtist_), "%s", snap.artist);
      snprintf(lastCoverUrl_, sizeof(lastCoverUrl_), "%s", snap.coverUrl);
      lastCoverRev_ = snap.coverRev;
      lastCoverDoneSeen_ = coverDone;
      lastState_ = static_cast<int>(snap.state);
      lastVolume_ = static_cast<int>(snap.volume);
      lastPosBucket_ = posBucket;
      lastRunning_ = snap.running;
      lastConnected_ = snap.connected;
      lastMediaActive_ = snap.mediaActive;
      lastAirkanRunning_ = akRunning;
      lastAirkanLinked_ = akLinked;
      lastWifiConnected_ = snap.wifiConnected;
      lastWifiConnecting_ = wifiConnecting_;
      requestUpdate();
    }
  }
}

void MiPlayActivity::drawTransportRow(const Rect& prevR, const Rect& playR, const Rect& nextR, const bool playing) const {
  // Prev / Next: clean bordered square buttons with vector |◀ / ▶| icons.
  for (int i = 0; i < 2; ++i) {
    const Rect r = (i == 0) ? prevR : nextR;
    renderer.drawRect(r.x, r.y, r.width, r.height, 2, true);
    const int cx = r.x + r.width / 2;
    const int cy = r.y + r.height / 2;
    if (i == 0) {
      // |◀  : bar on left (cx-11..cx-7), triangle tip pointing left at cx-3, base to cx+11
      renderer.fillRect(cx - 11, cy - 13, 4, 26, true);
      drawTriangle(renderer, cx - 3, cy, 12, -1, true);
    } else {
      // ▶|  : triangle base at cx-11 tip pointing right at cx+3, bar on right (cx+7..cx+11)
      drawTriangle(renderer, cx + 3, cy, 12, 1, true);
      renderer.fillRect(cx + 7, cy - 13, 4, 26, true);
    }
  }

  // Play / Pause: large solid circle with white icon (state changes only on toggle).
  const int cx = playR.x + playR.width / 2;
  const int cy = playR.y + playR.height / 2;
  drawFilledDisc(renderer, cx, cy, playR.width / 2, true);
  if (playing) {
    renderer.fillRect(cx - 13, cy - 14, 8, 28, false);
    renderer.fillRect(cx + 5, cy - 14, 8, 28, false);
  } else {
    drawTriangle(renderer, cx + 11, cy, 15, 1, false);
  }
}

void MiPlayActivity::drawCoverArt(const Rect& innerBox, const bool useBitmap) const {
  bool drawn = false;
#if defined(ESP_PLATFORM)
  if (useBitmap && Storage.exists(kCoverBmpPath)) {
    HalFile file;
    if (Storage.openFileForRead("MIP", kCoverBmpPath, file)) {
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() == BmpReaderError::Ok && bitmap.getWidth() > 0 && bitmap.getHeight() > 0) {
        const int bw = bitmap.getWidth();
        const int bh = bitmap.getHeight();
        const float scale = std::min({1.0f, static_cast<float>(innerBox.width) / bw, static_cast<float>(innerBox.height) / bh});
        const int w = std::max(1, static_cast<int>(bw * scale));
        const int h = std::max(1, static_cast<int>(bh * scale));
        const int drawX = innerBox.x + (innerBox.width - w) / 2;
        const int drawY = innerBox.y + (innerBox.height - h) / 2;

        uint8_t grayRow[512] = {};
        uint8_t fileRow[1024] = {};
        int cachedSrcY = -1;
        bool rowOk = true;
        for (int ry = 0; ry < h && rowOk; ++ry) {
          const int srcY = (ry * bh) / h;
          if (srcY != cachedSrcY) {
            if (bitmap.readRowGray(srcY, grayRow, fileRow) != BmpReaderError::Ok) {
              rowOk = false;
              break;
            }
            cachedSrcY = srcY;
          }
          for (int rx = 0; rx < w; ++rx) {
            const uint8_t lum = grayRow[(rx * bw) / w];
            if (miplay_halftone::isInk(rx, ry, lum)) renderer.drawPixel(drawX + rx, drawY + ry, true);
          }
        }
        drawn = rowOk;
      }
      file.close();
    }
  }
#else
  (void)useBitmap;
#endif

  if (!drawn) {
    // Clean matte vinyl emblem centered inside the framed cover (static, no animation).
    const int cx = innerBox.x + innerBox.width / 2;
    const int cy = innerBox.y + innerBox.height / 2;
    const int rOuter = std::min(innerBox.width, innerBox.height) / 2 - 6;
    drawFilledDisc(renderer, cx, cy, rOuter, true);
    for (int rr = rOuter - 12; rr > rOuter - 52; rr -= 10) {
      drawCircleRing(renderer, cx, cy, rr, 1, false);
    }
    const int rLabel = std::max(24, rOuter * 34 / 100);
    drawFilledDisc(renderer, cx, cy, rLabel, false);
    drawCircleRing(renderer, cx, cy, rLabel - 5, 1, true);
    drawFilledDisc(renderer, cx, cy, 6, true);
  }
}

void MiPlayActivity::render(RenderLock&&) {
  // Active OptionPopup draws itself over the retained framebuffer and presents.
  if (optionPopup.processRender(renderer, mappedInput)) return;

  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const Rect header = UITheme::getInstance().getHeaderRect(renderer, true, false);
  const int contentX = safe.x + metrics.contentSidePadding;
  const int contentW = std::max(1, safe.width - metrics.contentSidePadding * 2);
  const int contentTop = header.y + header.height + metrics.verticalSpacing;
  const int areaBottom = safe.y + safe.height - 44;  // reserve footer button hints band
  const int areaH = std::max(1, areaBottom - contentTop);

  const auto snap = miplay::snapshot();
  const bool akRunning = airkan_remote::running();
  const bool akLinked = airkan_remote::connected();
  const bool playing = (snap.state == miplay::PlayState::Playing);

  renderer.clearScreen();
  GUI.drawHeader(renderer, header, tr(STR_MIPLAY_TITLE));

  const int lineH12 = renderer.getLineHeight(UI_12_FONT_ID);
  const int lineH18 = renderer.getLineHeight(NOTOSANS_18_FONT_ID);
  const int gapBase = 11;
  const int transportH = 74;
  const int volumeH = 38;
  const int subRowH = 36;
  const bool hasNotice = (noticeStrId_ != StrId::STR_NONE_OPT);
  const int noticeH = hasNotice ? (lineH12 + 14) : 0;

  const int titleBlockH = lineH18 + 6 + lineH12;
  const int progBlockH = 6 + 8 + lineH12;  // bar 6 + 8 gap + times
  const int fixedH = lineH12 + noticeH + titleBlockH + progBlockH + transportH + volumeH + subRowH + 6 * gapBase;
  const int coverAvail = std::max(100, areaH - fixedH);
  const int coverSide = std::max(110, std::min({248, coverAvail, contentW}));
  const int totalH = fixedH + coverSide;
  int y = contentTop + std::max(0, (areaH - totalH) / 2);

  // 1. Clean status strip: status dot + play state text on left; tiny AirKan status on right only when active.
  const int statusCy = y + lineH12 / 2;
  if (playing) drawFilledDisc(renderer, contentX + 5, statusCy, 4, true);
  else drawCircleRing(renderer, contentX + 5, statusCy, 4, 1, true);

  std::string miplayStatus = tr(STR_MIPLAY_STATUS_OFF);
  if (wifiConnecting_) miplayStatus = tr(STR_MIPLAY_WIFI_CONNECTING);
  else if (snap.running && snap.connected) {
    if (playing) miplayStatus = tr(STR_MIPLAY_PLAYING);
    else if (snap.state == miplay::PlayState::Paused) miplayStatus = tr(STR_MIPLAY_PAUSED);
    else miplayStatus = tr(STR_MIPLAY_STOPPED);
  } else if (snap.running) {
    miplayStatus = tr(STR_MIPLAY_STATUS_WAITING);
  }
  const std::string miplayLine = renderer.truncatedText(UI_12_FONT_ID, miplayStatus.c_str(), contentW - 110);
  renderer.drawText(UI_12_FONT_ID, contentX + 16, y, miplayLine.c_str());

  if (akRunning) {
    const std::string akLine = std::string("AirKan: ") + (akLinked ? tr(STR_MIPLAY_AIRKAN_LINKED) : tr(STR_MIPLAY_AIRKAN_LISTENING));
    const int akW = renderer.getTextWidth(UI_12_FONT_ID, akLine.c_str());
    renderer.drawText(UI_12_FONT_ID, contentX + contentW - akW, y, akLine.c_str());
  }
  y += lineH12 + gapBase;

  if (hasNotice) {
    const int boxH = lineH12 + 10;
    renderer.drawRect(contentX, y, contentW, boxH, 1, true);
    renderer.drawText(UI_12_FONT_ID, contentX + 8, y + 5,
                      renderer.truncatedText(UI_12_FONT_ID, I18N.get(noticeStrId_), contentW - 16).c_str());
  }
  y += noticeH;

  // 2. Framed square album art.
  const Rect coverBox{contentX + (contentW - coverSide) / 2, y, coverSide, coverSide};
  coverRect_ = coverBox;
  renderer.drawRect(coverBox.x, coverBox.y, coverBox.width, coverBox.height, 2, true);
#if defined(ESP_PLATFORM)
  const bool useBitmap = (snap.coverUrl[0] != '\0' && strcmp(snap.coverUrl, s_coverLoadedUrl) == 0);
#else
  const bool useBitmap = false;
#endif
  drawCoverArt(Rect(coverBox.x + 5, coverBox.y + 5, coverBox.width - 10, coverBox.height - 10), useBitmap);
  y += coverSide + gapBase;

  // 3. Centered track title + artist/album.
  const char* titleSrc = snap.title[0] ? snap.title : tr(STR_MIPLAY_NO_TRACK);
  const std::string title = renderer.truncatedText(NOTOSANS_18_FONT_ID, titleSrc, contentW - 16);
  const int titleW = renderer.getTextWidth(NOTOSANS_18_FONT_ID, title.c_str(), EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_18_FONT_ID, contentX + std::max(0, (contentW - titleW) / 2), y, title.c_str(), true,
                    EpdFontFamily::BOLD);
  y += lineH18 + 6;

  std::string sub;
  if (snap.artist[0] && snap.album[0]) sub = std::string(snap.artist) + " - " + snap.album;
  else if (snap.artist[0]) sub = snap.artist;
  else sub = tr(STR_MIPLAY_STATUS_WAITING);
  const std::string subTrunc = renderer.truncatedText(UI_12_FONT_ID, sub.c_str(), contentW - 24);
  const int subW = renderer.getTextWidth(UI_12_FONT_ID, subTrunc.c_str());
  renderer.drawText(UI_12_FONT_ID, contentX + std::max(0, (contentW - subW) / 2), y, subTrunc.c_str());
  y += lineH12 + gapBase;

  // 4. Slim progress scrubber with current/total time.
  const int barX = contentX;
  const int barW = contentW;
  renderer.drawRect(barX, y, barW, 6, 1, true);
  if (snap.durationMs > 0 && snap.positionMs > 0) {
    const int fillW = static_cast<int>((barW - 2) * std::min<uint64_t>(snap.positionMs, snap.durationMs) / snap.durationMs);
    if (fillW > 0) renderer.fillRect(barX + 1, y + 1, fillW, 4, true);
  }
  y += 14;  // 6px bar + 8px spacing
  char posStr[16], durStr[16];
  formatMs(snap.positionMs, posStr, sizeof(posStr));
  formatMs(snap.durationMs, durStr, sizeof(durStr));
  renderer.drawText(UI_12_FONT_ID, barX, y, posStr);
  const int durW = renderer.getTextWidth(UI_12_FONT_ID, durStr);
  renderer.drawText(UI_12_FONT_ID, barX + barW - durW, y, durStr);
  y += lineH12 + gapBase;

  // 5. Icon transport row: |<   (big circle)   >|
  const int sideS = 58;
  const int midS = 76;
  const int groupSpan = sideS * 2 + midS + 48;  // 24px gaps around center
  const int groupX = contentX + std::max(0, (contentW - groupSpan) / 2);
  prevRect_ = Rect(groupX, y + (transportH - sideS) / 2, sideS, sideS);
  playRect_ = Rect(groupX + sideS + 24, y + (transportH - midS) / 2, midS, midS);
  nextRect_ = Rect(playRect_.x + playRect_.width + 24, y + (transportH - sideS) / 2, sideS, sideS);
  drawTransportRow(prevRect_, playRect_, nextRect_, playing);
  y += transportH + gapBase;

  // 6. Volume row: label  [-]  bar  [+]  %.
  const char* volLabel = tr(STR_MIPLAY_VOLUME);
  const int volLabelW = renderer.getTextWidth(UI_12_FONT_ID, volLabel);
  renderer.drawText(UI_12_FONT_ID, contentX, y + (volumeH - lineH12) / 2, volLabel);
  const int btnS = 34;
  volMinusRect_ = Rect(contentX + volLabelW + 12, y + (volumeH - btnS) / 2, btnS, btnS);

  char volBuf[32];
  snprintf(volBuf, sizeof(volBuf), "%u%%", static_cast<unsigned>(snap.volume));
  const int volTextW = std::max(34, renderer.getTextWidth(UI_12_FONT_ID, volBuf));
  const int volTextX = contentX + contentW - volTextW;
  volPlusRect_ = Rect(volTextX - 10 - btnS, y + (volumeH - btnS) / 2, btnS, btnS);

  for (int i = 0; i < 2; ++i) {
    const Rect r = (i == 0) ? volMinusRect_ : volPlusRect_;
    renderer.drawRect(r.x, r.y, r.width, r.height, 1, true);
    renderer.fillRect(r.x + 9, r.y + r.height / 2 - 1, r.width - 18, 2, true);
    if (i == 1) renderer.fillRect(r.x + r.width / 2 - 1, r.y + 9, 2, r.height - 18, true);
  }
  const int vBarX = volMinusRect_.x + volMinusRect_.width + 12;
  const int vBarW = std::max(30, volPlusRect_.x - 12 - vBarX);
  const int vBarY = y + volumeH / 2 - 3;
  renderer.drawRect(vBarX, vBarY, vBarW, 6, 1, true);
  const int vFill = (vBarW - 2) * std::min<uint32_t>(snap.volume, 100) / 100;
  if (vFill > 0) renderer.fillRect(vBarX + 1, vBarY + 1, vFill, 4, true);
  renderer.drawText(UI_12_FONT_ID, volTextX, y + (volumeH - lineH12) / 2, volBuf);
  y += volumeH + gapBase;

  // 7. Two understated text entries (no ON/OFF switch boxes).
  const int halfW = (contentW - 14) / 2;
  timerRect_ = Rect(contentX, y, halfW, subRowH);
  settingsRect_ = Rect(contentX + halfW + 14, y, contentW - halfW - 14, subRowH);
  renderer.drawRect(timerRect_.x, timerRect_.y, timerRect_.width, timerRect_.height, 1, true);
  renderer.drawRect(settingsRect_.x, settingsRect_.y, settingsRect_.width, settingsRect_.height, 1, true);

  const std::string timerLabel = std::string(tr(STR_MIPLAY_SLEEP_TIMER)) + "  " + miplay::sleepTimerValueStr();
  const std::string timerTrunc = renderer.truncatedText(UI_12_FONT_ID, timerLabel.c_str(), timerRect_.width - 10);
  const int timerTw = renderer.getTextWidth(UI_12_FONT_ID, timerTrunc.c_str());
  renderer.drawText(UI_12_FONT_ID, timerRect_.x + (timerRect_.width - timerTw) / 2, timerRect_.y + (subRowH - lineH12) / 2,
                    timerTrunc.c_str());

  const char* setLabel = tr(STR_MIPLAY_SETTINGS);
  const int setTw = renderer.getTextWidth(UI_12_FONT_ID, setLabel);
  renderer.drawText(UI_12_FONT_ID, settingsRect_.x + (settingsRect_.width - setTw) / 2,
                    settingsRect_.y + (subRowH - lineH12) / 2, setLabel);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_MIPLAY_PLAYPAUSE), tr(STR_MIPLAY_PREV), tr(STR_MIPLAY_NEXT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  const bool doClean = cleanRefreshPending_ || fastRefreshesSinceClean_ >= 11;
  cleanRefreshPending_ = false;
  if (doClean) {
    fastRefreshesSinceClean_ = 0;
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  } else {
    ++fastRefreshesSinceClean_;
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }
}

#endif  // CROSSMUX_CAP_MIPLAY
