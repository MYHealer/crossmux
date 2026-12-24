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
#include "MiPlayHalftone.h"
#include <WiFi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "NetworkStartup.h"
#include "WifiCredentialStore.h"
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

#if defined(ESP_PLATFORM)
constexpr char kCoverDir[] = "/.crosspoint/miplay";
constexpr char kCoverRawPath[] = "/.crosspoint/miplay/cover.src";
constexpr char kCoverPartBmpPath[] = "/.crosspoint/miplay/cover.bmp.part";
constexpr char kCoverBmpPath[] = "/.crosspoint/miplay/cover.v2.bmp";
constexpr int kCoverPixelSize = 220;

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
  cleanRefreshPending_ = true;
  fastRefreshesSinceClean_ = 0;
  lastTimerBucket_ = UINT32_MAX;
  lastArtist_[0] = '\0';
  lastCoverUrl_[0] = '\0';
  lastState_ = -1;

  // Open MiPlay like a radio app: start listening right away.
  beginStartMiPlay();
  requestUpdate();
}

void MiPlayActivity::onExit() {
  // Music and AirKan deliberately keep running in the background.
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

  if (mappedInput.wasReleased(Button::Back)) {
    // Return to Apps without stopping music; miplay::isPlaying() keeps deep sleep blocked.
    activityManager.goToApps();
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
  const auto toggleAirkan = [this]() {
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
    airkan_remote::setEnabled(!airkan_remote::running(), &renderer);
#endif
  };

  // Button-only shortcuts (the WAVESHARE_EPAPER_397 profile sets NO_TOUCH, so
  // touch callbacks never fire on hardware or simulator; touch chips below are
  // a bonus on touch builds). wasLongPressed suppresses the matching release.
  if (mappedInput.wasLongPressed(Button::Confirm, 700)) {
    miplay::setSleepTimerMinutes(miplay::nextSleepTimerMinutes());
    dirty = true;
  }
  if (mappedInput.wasLongPressed(Button::Up, 700)) {
    toggleAirkan();
    dirty = true;
  }
  if (mappedInput.wasLongPressed(Button::Down, 700)) {
    if (miplay::running()) {
      miplay::stop();
      wifiConnecting_ = false;
      noticeStrId_ = StrId::STR_NONE_OPT;
    } else {
      beginStartMiPlay();
    }
    dirty = true;
  }

  if (mappedInput.wasReleased(Button::Confirm)) {
    if (!miplay::running()) {
      beginStartMiPlay();
    } else {
      miplay::togglePlayPause();
    }
    dirty = true;
  }
  if (mappedInput.wasReleased(Button::Left)) {
    miplay::prevTrack();
    dirty = true;
  }
  if (mappedInput.wasReleased(Button::Right)) {
    miplay::nextTrack();
    dirty = true;
  }
  // Use ONLY logical Up/Down here: under default sideButtonLayout=PREV_NEXT,
  // physical BTN_UP maps to both logical Up and logical PageBack (and BTN_DOWN
  // maps to both Down and PageForward), so OR-ing Page* would apply +5 and -5
  // on the same press and cancel volume changes to zero.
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
    } else if (hitRect(playRect_, tx, ty)) {
      if (!miplay::running()) {
        beginStartMiPlay();
      } else {
        miplay::togglePlayPause();
      }
      dirty = true;
    } else if (hitRect(nextRect_, tx, ty)) {
      miplay::nextTrack();
      dirty = true;
    } else if (hitRect(volMinusRect_, tx, ty)) {
      miplay::adjustVolume(-5);
      dirty = true;
    } else if (hitRect(volPlusRect_, tx, ty)) {
      miplay::adjustVolume(5);
      dirty = true;
    } else if (hitRect(miplayToggleRect_, tx, ty)) {
      if (miplay::running()) {
        miplay::stop();
        wifiConnecting_ = false;
        noticeStrId_ = StrId::STR_NONE_OPT;
      } else {
        beginStartMiPlay();
      }
      dirty = true;
    } else if (hitRect(airkanToggleRect_, tx, ty)) {
      toggleAirkan();
      dirty = true;
    } else if (hitRect(timerToggleRect_, tx, ty)) {
      miplay::setSleepTimerMinutes(miplay::nextSleepTimerMinutes());
      dirty = true;
    } else if (hitRect(coverRect_, tx, ty)) {
      // Tap cover retries a failed/missed cover fetch (static redraw only).
      lastAttemptedCoverRev_ = UINT32_MAX;
      dirty = true;
    }
  }

  const auto snap = miplay::snapshot();
  const bool akRunning = airkan_remote::running();
  const bool akLinked = airkan_remote::connected();

  // Album art download on worker thread when cover URL changes.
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
      trackOrCoverChanged || strcmp(lastArtist_, snap.artist) != 0 ||
      lastState_ != static_cast<int>(snap.state) ||
      lastVolume_ != static_cast<int>(snap.volume) || lastPosBucket_ != posBucket || lastRunning_ != snap.running ||
      lastConnected_ != snap.connected || lastAirkanRunning_ != akRunning || lastAirkanLinked_ != akLinked ||
      lastWifiConnected_ != snap.wifiConnected || lastWifiConnecting_ != wifiConnecting_ ||
      timerBucket != lastTimerBucket_ || lastState_ < 0;

  if (dirty || stateChanged || coverUpdated) {
    const uint32_t now = millis();
    if (dirty || coverUpdated || trackOrCoverChanged || lastRenderMs_ == 0 ||
        now - lastRenderMs_ >= kEinkMinRefreshIntervalMs) {
      lastRenderMs_ = now;
      // New track cover or fresh playback start gets a ghost-cleaning HALF waveform.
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
      lastAirkanRunning_ = akRunning;
      lastAirkanLinked_ = akLinked;
      lastWifiConnected_ = snap.wifiConnected;
      lastWifiConnecting_ = wifiConnecting_;
      requestUpdate();
    }
  }
}

void MiPlayActivity::drawPlayIcon(const Rect& box, const bool playing) const {
  // Drawn inside a solid (black) button, so use white (state=false) ink.
  const int cx = box.x + box.width / 2;
  const int cy = box.y + box.height / 2;
  if (playing) {
    renderer.fillRect(cx - 14, cy - 16, 9, 32, false);
    renderer.fillRect(cx + 5, cy - 16, 9, 32, false);
  } else {
    const int halfH = 17;
    for (int dy = -halfH; dy <= halfH; ++dy) {
      const int len = static_cast<int>((halfH - std::abs(dy)) * 1.4);
      if (len > 0) renderer.fillRect(cx - 12, cy + dy, len, 1, false);
    }
  }
}

void MiPlayActivity::drawCoverArt(const Rect& box, const bool useBitmap, const miplay::PlayState state) const {
  bool drawn = false;
#if defined(ESP_PLATFORM)
  if (useBitmap && Storage.exists(kCoverBmpPath)) {
    HalFile file;
    if (Storage.openFileForRead("MIP", kCoverBmpPath, file)) {
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() == BmpReaderError::Ok && bitmap.getWidth() > 0 && bitmap.getHeight() > 0) {
        const int bw = bitmap.getWidth();
        const int bh = bitmap.getHeight();
        const float scale = std::min({1.0f, static_cast<float>(box.width) / bw, static_cast<float>(box.height) / bh});
        const int w = std::max(1, static_cast<int>(bw * scale));
        const int h = std::max(1, static_cast<int>(bh * scale));
        const int drawX = box.x + (box.width - w) / 2;
        const int drawY = box.y + (box.height - h) / 2;

        // 2-bit Gray2 source -> black/white point stretch + 4x4 Bayer halftone on
        // the plain 1-bit framebuffer. No gray-plane pass, so subsequent 5s
        // progress FAST_REFRESH ticks never corrupt a differential baseline.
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
            if (miplay_halftone::isInk(rx, ry, lum)) {
              renderer.drawPixel(drawX + rx, drawY + ry, true);
            }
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
    // Static vinyl record: NO rotation/animation (e-ink friendly).
    const int cx = box.x + box.width / 2;
    const int cy = box.y + box.height / 2;
    const int rOuter = std::min(box.width, box.height) / 2 - 4;
    drawFilledDisc(renderer, cx, cy, rOuter, true);
    for (int rr = rOuter - 10; rr > rOuter - 36; rr -= 9) {
      drawCircleRing(renderer, cx, cy, rr, 1, false);
    }
    const int rLabel = std::max(20, rOuter / 3);
    drawFilledDisc(renderer, cx, cy, rLabel, false);
    drawCircleRing(renderer, cx, cy, rLabel - 4, 1, true);
    drawFilledDisc(renderer, cx, cy, 6, true);
  }

  // Static tonearm (citou): angle depends ONLY on Playing vs Paused/Stopped,
  // never animated continuously.
  const int px = box.x + box.width - 6;
  const int py = box.y + 2;
  const bool onRecord = (state == miplay::PlayState::Playing);
  const int tx = onRecord ? (box.x + box.width * 68 / 100) : (box.x + box.width - 2);
  const int ty = onRecord ? (box.y + box.height * 66 / 100) : (box.y + box.height * 42 / 100);
  renderer.drawLine(px, py, tx, ty, 6, false);
  renderer.drawLine(px, py, tx, ty, 3, true);
  drawFilledDisc(renderer, px, py, 9, true);
  drawFilledDisc(renderer, px, py, 4, false);
  renderer.fillRect(tx - 4, ty - 5, 10, 12, true);
}

void MiPlayActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const Rect header = UITheme::getInstance().getHeaderRect(renderer, true, false);
  const int contentX = safe.x + metrics.contentSidePadding;
  const int contentW = std::max(1, safe.width - metrics.contentSidePadding * 2);
  const int contentTop = header.y + header.height + metrics.verticalSpacing;
  const int contentBottom = safe.y + safe.height;
  const int contentH = std::max(1, contentBottom - contentTop);

  const auto snap = miplay::snapshot();
  const bool akRunning = airkan_remote::running();
  const bool akLinked = airkan_remote::connected();

  renderer.clearScreen();
  GUI.drawHeader(renderer, header, tr(STR_MIPLAY_TITLE));

  const int lineH12 = renderer.getLineHeight(UI_12_FONT_ID);
  const int lineH18 = renderer.getLineHeight(NOTOSANS_18_FONT_ID);

  // Top status strip: MiPlay link state on left, AirKan state on right.
  std::string miplayStatus = tr(STR_MIPLAY_STATUS_OFF);
  if (wifiConnecting_) {
    miplayStatus = tr(STR_MIPLAY_WIFI_CONNECTING);
  } else if (snap.running && snap.connected) {
    // Show explicit playback state text on the status strip (not only the vector icon),
    // so button/non-touch users can tell playing vs paused at a glance.
    if (snap.state == miplay::PlayState::Playing) miplayStatus = std::string("MiPlay: ") + tr(STR_MIPLAY_PLAYING);
    else if (snap.state == miplay::PlayState::Paused) miplayStatus = std::string("MiPlay: ") + tr(STR_MIPLAY_PAUSED);
    else miplayStatus = std::string("MiPlay: ") + tr(STR_MIPLAY_STOPPED);
  } else if (snap.running) {
    miplayStatus = tr(STR_MIPLAY_STATUS_WAITING);
  }

  const std::string miplayLine = renderer.truncatedText(UI_12_FONT_ID, miplayStatus.c_str(), contentW * 62 / 100);
  renderer.drawText(UI_12_FONT_ID, contentX, contentTop, miplayLine.c_str());

  const char* akState = akLinked ? tr(STR_MIPLAY_AIRKAN_LINKED) : (akRunning ? tr(STR_MIPLAY_AIRKAN_LISTENING) : tr(STR_MIPLAY_OFF));
  const std::string akLine = std::string("AirKan: ") + akState;
  const int akW = renderer.getTextWidth(UI_12_FONT_ID, akLine.c_str());
  renderer.drawText(UI_12_FONT_ID, contentX + contentW - akW, contentTop, akLine.c_str());

  const bool hasNotice = (noticeStrId_ != StrId::STR_NONE_OPT);
  const int noticeBlockH = hasNotice ? (lineH12 + 18) : 0;

  const int transportH = 58;
  const int volumeH = 48;
  const int toggleH = 44;
  const int fixedBelowCover = 14 + lineH18 + 6 + lineH12 + 14 + 10 + 4 + lineH12 + 10 + transportH + 10 + volumeH + 8 + toggleH;
  const int availableForCover = contentH - lineH12 - 8 - noticeBlockH - fixedBelowCover;
  const int coverSide = std::max(110, std::min(196, availableForCover));
  const int coverY = contentTop + lineH12 + 8 + noticeBlockH;
  const Rect coverBox{contentX + (contentW - coverSide) / 2, coverY, coverSide, coverSide};
  coverRect_ = coverBox;

  if (hasNotice) {
    const int ny = contentTop + lineH12 + 4;
    renderer.drawRect(contentX, ny, contentW, lineH12 + 10, 2, true);
    renderer.drawText(UI_12_FONT_ID, contentX + 8, ny + 5,
                      renderer.truncatedText(UI_12_FONT_ID, I18N.get(noticeStrId_), contentW - 16).c_str());
  }

#if defined(ESP_PLATFORM)
  const bool useBitmap = (snap.coverUrl[0] != '\0' && strcmp(snap.coverUrl, s_coverLoadedUrl) == 0);
#else
  const bool useBitmap = false;
#endif
  drawCoverArt(coverBox, useBitmap, snap.state);

  int y = coverBox.y + coverBox.height + 14;

  // Centered song title + artist/album.
  const char* titleSrc = snap.title[0] ? snap.title : tr(STR_MIPLAY_NO_TRACK);
  const std::string title = renderer.truncatedText(NOTOSANS_18_FONT_ID, titleSrc, contentW - 16);
  const int titleW = renderer.getTextWidth(NOTOSANS_18_FONT_ID, title.c_str(), EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_18_FONT_ID, contentX + std::max(0, (contentW - titleW) / 2), y, title.c_str(), true,
                    EpdFontFamily::BOLD);
  y += lineH18 + 6;

  std::string sub;
  if (snap.artist[0] && snap.album[0]) sub = std::string(snap.artist) + " - " + snap.album;
  else if (snap.artist[0]) sub = snap.artist;
  else sub = miplay::isPlaying() ? tr(STR_MIPLAY_PLAYING) : tr(STR_MIPLAY_STOPPED);
  const std::string subTrunc = renderer.truncatedText(UI_12_FONT_ID, sub.c_str(), contentW - 24);
  const int subW = renderer.getTextWidth(UI_12_FONT_ID, subTrunc.c_str());
  renderer.drawText(UI_12_FONT_ID, contentX + std::max(0, (contentW - subW) / 2), y, subTrunc.c_str());
  y += lineH12 + 14;

  // Progress bar with left current time and right total duration.
  const int barX = contentX + 8;
  const int barW = contentW - 16;
  renderer.drawRect(barX, y, barW, 10, 2, true);
  if (snap.durationMs > 0 && snap.positionMs > 0) {
    const int fillW = static_cast<int>((barW - 4) * std::min<uint64_t>(snap.positionMs, snap.durationMs) / snap.durationMs);
    if (fillW > 0) renderer.fillRect(barX + 2, y + 2, fillW, 6, true);
  }
  y += 14;
  char posStr[16], durStr[16];
  formatMs(snap.positionMs, posStr, sizeof(posStr));
  formatMs(snap.durationMs, durStr, sizeof(durStr));
  renderer.drawText(UI_12_FONT_ID, barX, y, posStr);
  const int durW = renderer.getTextWidth(UI_12_FONT_ID, durStr);
  renderer.drawText(UI_12_FONT_ID, barX + barW - durW, y, durStr);
  y += lineH12 + 10;

  // Transport buttons: Prev | Play/Pause (big inverted) | Next.
  const int gap = 12;
  const int sideW = std::min(112, contentW * 26 / 100);
  const int midW = std::max(120, contentW - sideW * 2 - gap * 2);
  prevRect_ = Rect(contentX, y, sideW, transportH);
  playRect_ = Rect(prevRect_.x + prevRect_.width + gap, y, midW, transportH);
  nextRect_ = Rect(playRect_.x + playRect_.width + gap, y, sideW, transportH);

  for (int i = 0; i < 2; ++i) {
    const Rect r = (i == 0) ? prevRect_ : nextRect_;
    renderer.drawRect(r.x, r.y, r.width, r.height, 2, true);
    const char* lbl = (i == 0) ? tr(STR_MIPLAY_PREV) : tr(STR_MIPLAY_NEXT);
    const std::string t = renderer.truncatedText(UI_12_FONT_ID, lbl, r.width - 12);
    const int tw = renderer.getTextWidth(UI_12_FONT_ID, t.c_str(), EpdFontFamily::BOLD);
    renderer.drawText(UI_12_FONT_ID, r.x + (r.width - tw) / 2, r.y + (r.height - lineH12) / 2, t.c_str(), true,
                      EpdFontFamily::BOLD);
  }
  const bool playing = (snap.state == miplay::PlayState::Playing);
  renderer.fillRect(playRect_.x, playRect_.y, playRect_.width, playRect_.height, true);
  drawPlayIcon(playRect_, playing);
  y += transportH + 10;

  // Volume row: [-] + bar + % + [+].
  const int btnS = 42;
  volMinusRect_ = Rect(contentX, y + 2, btnS, btnS);
  volPlusRect_ = Rect(contentX + contentW - btnS, y + 2, btnS, btnS);
  renderer.drawRect(volMinusRect_.x, volMinusRect_.y, volMinusRect_.width, volMinusRect_.height, 2, true);
  renderer.drawRect(volPlusRect_.x, volPlusRect_.y, volPlusRect_.width, volPlusRect_.height, 2, true);
  renderer.fillRect(volMinusRect_.x + 12, volMinusRect_.y + btnS / 2 - 1, btnS - 24, 3, true);
  renderer.fillRect(volPlusRect_.x + 12, volPlusRect_.y + btnS / 2 - 1, btnS - 24, 3, true);
  renderer.fillRect(volPlusRect_.x + btnS / 2 - 1, volPlusRect_.y + 12, 3, btnS - 24, true);

  char volBuf[32];
  snprintf(volBuf, sizeof(volBuf), "%u%%", static_cast<unsigned>(snap.volume));
  const int volTextW = renderer.getTextWidth(UI_12_FONT_ID, volBuf);
  const int vBarX = volMinusRect_.x + volMinusRect_.width + 12;
  const int vBarW = std::max(40, contentW - (btnS + 12) * 2 - volTextW - 12);
  const int vBarY = volMinusRect_.y + btnS / 2 - 5;
  renderer.drawRect(vBarX, vBarY, vBarW, 10, 2, true);
  const int vFill = (vBarW - 4) * std::min<uint32_t>(snap.volume, 100) / 100;
  if (vFill > 0) renderer.fillRect(vBarX + 2, vBarY + 2, vFill, 6, true);
  renderer.drawText(UI_12_FONT_ID, vBarX + vBarW + 8, volMinusRect_.y + (btnS - lineH12) / 2, volBuf);
  y += volumeH + 8;

  // Bottom row: MiPlay receiver + AirKan + music sleep timer (3 equal touch buttons).
  const int thirdW = (contentW - 20) / 3;
  miplayToggleRect_ = Rect(contentX, y, thirdW, toggleH);
  airkanToggleRect_ = Rect(contentX + thirdW + 10, y, thirdW, toggleH);
  timerToggleRect_ = Rect(contentX + (thirdW + 10) * 2, y, contentW - (thirdW + 10) * 2, toggleH);

  char mpBtn[64];
  snprintf(mpBtn, sizeof(mpBtn), "MiPlay %s", miplay::running() ? tr(STR_STATE_ON) : tr(STR_STATE_OFF));
  char akBtn[64];
  snprintf(akBtn, sizeof(akBtn), "AirKan %s", akRunning ? tr(STR_STATE_ON) : tr(STR_STATE_OFF));
  char tmBtn[64];
  miplay::formatSleepTimerCompact(tmBtn, sizeof(tmBtn));

  const Rect btns[3] = {miplayToggleRect_, airkanToggleRect_, timerToggleRect_};
  const char* labels3[3] = {mpBtn, akBtn, tmBtn};
  const bool on3[3] = {miplay::running(), akRunning, miplay::sleepTimerDisplayBucket() != 0};
  for (int i = 0; i < 3; ++i) {
    renderer.drawRect(btns[i].x, btns[i].y, btns[i].width, btns[i].height, 2, true);
    if (on3[i]) renderer.fillRect(btns[i].x, btns[i].y, 4, btns[i].height, true);
    const int tw = renderer.getTextWidth(UI_12_FONT_ID, labels3[i]);
    const int tx = btns[i].x + std::max(6, (btns[i].width - tw) / 2);
    renderer.drawText(UI_12_FONT_ID, tx, btns[i].y + (toggleH - lineH12) / 2, labels3[i]);
  }

  // Bottom hints: Back returns to Apps while music keeps playing in background.
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_MIPLAY_PLAYPAUSE), tr(STR_MIPLAY_PREV), tr(STR_MIPLAY_NEXT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  // Borrowed from KOReader's UIManager and CrossMux's own ReaderRefresh.h:
  // FAST_REFRESH for small deltas (progress/volume), HALF_REFRESH cleaning
  // waveform on cover/track changes and promoted every ~12 fast refreshes to
  // prevent residual buildup -- never any per-frame or animated redraws.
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
