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
#include <WiFi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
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

void formatMs(const uint64_t ms, char* out, const size_t cap) {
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
  const int baseW = static_cast<int>(halfH * 1.2f);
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

void drawCentered(const GfxRenderer& renderer, const uint32_t fontId, const int centerX, const int y,
                  const std::string& text, const int maxW, const bool bold = false) {
  const EpdFontFamily::Style fam = bold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
  const std::string clipped = renderer.truncatedText(fontId, text.c_str(), maxW);
  const int tw = renderer.getTextWidth(fontId, clipped.c_str(), fam);
  renderer.drawText(fontId, centerX - tw / 2, y, clipped.c_str(), true, fam);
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
    LOG_INF("MIPLAY", "Cover not JPEG/PNG (maybe WebP); keeping minimal vinyl art");
    return false;
  }

  if (Storage.exists(kCoverPartBmpPath)) Storage.remove(kCoverPartBmpPath);
  HalFile input;
  HalFile output;
  bool ok = false;
  if (Storage.openFileForRead("MIP", kCoverRawPath, input) &&
      Storage.openFileForWrite("MIP", kCoverPartBmpPath, output)) {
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

  // Start receiver if needed; when pushed over a running cast this is a no-op.
  beginStartMiPlay();
  requestUpdate();
}

void MiPlayActivity::onExit() {
  // Music keeps playing in background; caller pops back to previous page.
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
    // The user stopped the receiver from the player itself: from now on the
    // player is a manually-opened screen. Without this the cast supervisor
    // reads the drop as "phone ended casting" and pops the player 2.5 s later.
    miplay_ui::autoPushedFlag() = false;
  } else {
    beginStartMiPlay();
  }
  requestUpdate();
}

// Receiver & AirKan settings live ONLY inside this secondary popup, never as
// switch boxes on the player face.
void MiPlayActivity::openSettingsPopup() {
  std::vector<std::string> items;
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
  const bool akOn = airkan_remote::running();
#else
  const bool akOn = false;
#endif
  items.push_back(std::string(tr(STR_MIPLAY_RECEIVER)) + "：" +
                  (miplay::running() ? tr(STR_MIPLAY_ON) : tr(STR_MIPLAY_OFF)));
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

  if (optionPopup.isActive()) {
    optionPopup.handleInput(mappedInput, [this] { requestUpdate(); });
    if (!optionPopup.isActive()) {
      cleanRefreshPending_ = true;
      requestUpdate();
    }
    return;
  }

#if defined(ESP_PLATFORM)
  if (wifiConnecting_) {
    if (WiFi.status() == WL_CONNECTED) {
      wifiConnecting_ = false;
      miplay::start();
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
      if (airkan_remote::enabled()) airkan_remote::start(&renderer);
#endif
      cleanRefreshPending_ = true;
      requestUpdate();
    } else if (millis() - connectStartMs_ >= kWifiConnectTimeoutMs) {
      wifiConnecting_ = false;
      noticeStrId_ = StrId::STR_MIPLAY_ERR_WIFI;
      cleanRefreshPending_ = true;
      requestUpdate();
    }
  }
#endif

  bool dirty = false;

  // Long-press Confirm (700 ms): open playback settings popup.
  if (mappedInput.wasLongPressed(Button::Confirm, 700)) {
    openSettingsPopup();
    return;
  }

  if (miplay_ui::requestSettingsPopupFlag()) {
    miplay_ui::requestSettingsPopupFlag() = false;
    openSettingsPopup();
    return;
  }
  if (miplay_ui::requestClosePlayerFlag()) {
    miplay_ui::requestClosePlayerFlag() = false;
    closePlayerToPrevious();
    return;
  }

  if (mappedInput.wasReleased(Button::Back)) {
    closePlayerToPrevious();
    return;
  }
  if (mappedInput.wasReleased(Button::Confirm)) {
    if (miplay::running()) {
      miplay::togglePlayPause();
    } else {
      beginStartMiPlay();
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
  // Only logical Up/Down (physical BTN_UP also aliases PageBack under PREV_NEXT).
  if (mappedInput.wasReleased(Button::Up)) {
    miplay::adjustVolume(5);
    dirty = true;
  }
  if (mappedInput.wasReleased(Button::Down)) {
    miplay::adjustVolume(-5);
    dirty = true;
  }

  if (mappedInput.hasTouch()) {
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
      if (hitRect(settingsBtnRect_, tx, ty)) {
        openSettingsPopup();
        return;
      }
      if (hitRect(playBtnRect_, tx, ty)) {
        miplay::togglePlayPause();
        dirty = true;
      } else if (hitRect(prevBtnRect_, tx, ty)) {
        miplay::prevTrack();
        dirty = true;
      } else if (hitRect(nextBtnRect_, tx, ty)) {
        miplay::nextTrack();
        dirty = true;
      } else if (hitRect(volumeSliderRect_, tx, ty)) {
        miplay::adjustVolume(tx < volumeSliderRect_.x + volumeSliderRect_.width / 2 ? -5 : 5);
        dirty = true;
      }
    }
  }

  if (dirty) {
    requestUpdate();
  }

  const auto snap = miplay::snapshot();
  if (snap.coverUrl[0] && (snap.coverRev != lastAttemptedCoverRev_)) {
    triggerCoverFetch(snap.coverRev, snap.coverUrl);
  }
#if defined(ESP_PLATFORM)
  const uint32_t coverDone = s_coverDoneCounter.load(std::memory_order_acquire);
#else
  const uint32_t coverDone = 0;
#endif
  const bool coverUpdated = coverDone != lastCoverDoneSeen_;

#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
  const bool akRunning = airkan_remote::running();
  const bool akLinked = airkan_remote::connected();
#else
  const bool akRunning = false;
  const bool akLinked = false;
#endif

  const uint64_t posBucket = snap.positionMs / 5000ULL;
  const bool trackOrCoverChanged = strcmp(lastTitle_, snap.title) != 0 || strcmp(lastCoverUrl_, snap.coverUrl) != 0;
  const bool stateChanged =
      trackOrCoverChanged || strcmp(lastArtist_, snap.artist) != 0 || lastState_ != static_cast<int>(snap.state) ||
      lastVolume_ != static_cast<int>(snap.volume) || lastPosBucket_ != posBucket || lastRunning_ != snap.running ||
      lastConnected_ != snap.connected || lastMediaActive_ != snap.mediaActive || lastAirkanRunning_ != akRunning ||
      lastAirkanLinked_ != akLinked || lastWifiConnected_ != snap.wifiConnected ||
      lastWifiConnecting_ != wifiConnecting_ || lastState_ < 0 || noticeStrId_ != StrId::STR_NONE_OPT;

  if (dirty || stateChanged || coverUpdated) {
    const uint32_t now = millis();
    if (dirty || coverUpdated || trackOrCoverChanged || lastRenderMs_ == 0 ||
        now - lastRenderMs_ >= kEinkMinRefreshIntervalMs) {
      lastRenderMs_ = now;
      if (trackOrCoverChanged || coverUpdated || (snap.running && !lastRunning_)) cleanRefreshPending_ = true;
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

void MiPlayActivity::drawCoverArt(const Rect& box) const {
  // Single clean hairline border, square gallery framing (no double frames).
  renderer.drawRect(box.x, box.y, box.width, box.height, 1, true);
  const Rect inner(box.x + 4, box.y + 4, box.width - 8, box.height - 8);
  bool drawn = false;

#if defined(ESP_PLATFORM)
  if (Storage.exists(kCoverBmpPath)) {
    HalFile file;
    if (Storage.openFileForRead("MIP", kCoverBmpPath, file)) {
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() == BmpReaderError::Ok && bitmap.getWidth() > 0 && bitmap.getHeight() > 0) {
        const int bw = bitmap.getWidth();
        const int bh = bitmap.getHeight();
        const float scale =
            std::min({1.0f, static_cast<float>(inner.width) / bw, static_cast<float>(inner.height) / bh});
        const int w = std::max(1, static_cast<int>(bw * scale));
        const int h = std::max(1, static_cast<int>(bh * scale));
        const int drawX = inner.x + (inner.width - w) / 2;
        const int drawY = inner.y + (inner.height - h) / 2;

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
            if (miplay_halftone::isInk(rx, ry, grayRow[(rx * bw) / w])) {
              renderer.drawPixel(drawX + rx, drawY + ry, true);
            }
          }
        }
        drawn = rowOk;
      }
      file.close();
    }
  }
#endif

  if (!drawn) {
    // Minimal line-art vinyl: plenty of white space, no dense groove stripes.
    const int cx = inner.x + inner.width / 2;
    const int cy = inner.y + inner.height / 2;
    const int baseR = std::min(inner.width, inner.height) / 2 - 8;
    drawCircleRing(renderer, cx, cy, baseR, 3);
    drawCircleRing(renderer, cx, cy, baseR * 76 / 100, 1);
    drawCircleRing(renderer, cx, cy, baseR * 40 / 100, 2);
    drawCircleRing(renderer, cx, cy, baseR * 28 / 100, 1);
    drawFilledDisc(renderer, cx, cy, 4, true);
  }
}

void MiPlayActivity::render(RenderLock&&) {
  if (optionPopup.processRender(renderer, mappedInput)) return;

  renderer.clearScreen();
  const auto snap = miplay::snapshot();

  // Pure music-player canvas: NO big "MiPlay" header, NO "MiPlay 播放中" status
  // banner, NO switch boxes (PocketBook/Boox pure player style).
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int centerX = safe.x + safe.width / 2;
  const int contentW = std::min(safe.width - 24, 440);

  // Subtle overflow entry in top-right corner: three tiny dots, no box.
  settingsBtnRect_ = Rect(safe.x + safe.width - 40, safe.y, 40, 36);
  for (int i = 0; i < 3; ++i) {
    drawFilledDisc(renderer, settingsBtnRect_.x + 10 + i * 10, settingsBtnRect_.y + 18, 2, true);
  }

  const int lineH12 = renderer.getLineHeight(UI_12_FONT_ID);
  const int lineH18 = renderer.getLineHeight(NOTOSANS_18_FONT_ID);
  const int bottomHintsReserve = 34;
  const int topStart = safe.y + 34;

  // Vertical rhythm: cover -> track/artist -> progress -> transport -> volume.
  int coverSize = std::min({safe.width * 64 / 100, 256});
  const int gap1 = 18;
  const int titleBlockH = lineH18 + 8 + lineH12;
  const int gap2 = 20;
  const int progressBlockH = 4 + 8 + lineH12;
  const int gap3 = 14;
  const int transportH = 72;
  const int gap4 = 18;
  const int volRowH = lineH12 + 8;
  const int totalNeeded = coverSize + gap1 + titleBlockH + gap2 + progressBlockH + gap3 + transportH + gap4 + volRowH;
  const int availH = safe.height - bottomHintsReserve - (topStart - safe.y);
  if (totalNeeded > availH) {
    coverSize = std::max(140, coverSize - (totalNeeded - availH));
  }

  const int coverX = centerX - coverSize / 2;
  const int coverY = topStart;
  drawCoverArt(Rect(coverX, coverY, coverSize, coverSize));

  int y = coverY + coverSize + gap1;
  // Track title: bold, centered. When no track yet, show a calm single hint line.
  std::string titleText;
  if (wifiConnecting_) {
    titleText = tr(STR_MIPLAY_WIFI_CONNECTING);
  } else if (snap.title[0]) {
    titleText = snap.title;
  } else if (!miplay::running()) {
    titleText = tr(STR_MIPLAY_STATUS_OFF);
  } else {
    titleText = tr(STR_MIPLAY_NO_TRACK);
  }
  drawCentered(renderer, NOTOSANS_18_FONT_ID, centerX, y, titleText, contentW, true);
  y += lineH18 + 8;

  std::string artistText = snap.artist;
  if (snap.album[0]) {
    if (!artistText.empty()) artistText += " - ";
    artistText += snap.album;
  }
  if (artistText.empty() && noticeStrId_ != StrId::STR_NONE_OPT) artistText = I18N.get(noticeStrId_);
  drawCentered(renderer, UI_12_FONT_ID, centerX, y, artistText, contentW, false);
  y += lineH12 + gap2;

  // Progress bar with small circular thumb; elapsed time left, total right.
  const int barW = contentW - 12;
  const int barX = centerX - barW / 2;
  const int barY = y + 4;
  const uint64_t dur = snap.durationMs > 0 ? static_cast<uint64_t>(snap.durationMs) : 0;
  const float frac = dur > 0 ? std::min(1.0f, static_cast<float>(snap.positionMs) / static_cast<float>(dur)) : 0.0f;
  renderer.fillRect(barX, barY, barW, 3, true);
  if (frac > 0.0f) {
    const int thumbX = barX + static_cast<int>((barW - 1) * frac);
    drawFilledDisc(renderer, thumbX, barY + 1, 6, true);
    // Ring outline so thumb stands out against black filled bar
  } else {
    drawFilledDisc(renderer, barX, barY + 1, 4, true);
  }

  char posBuf[16], durBuf[16];
  formatMs(snap.positionMs, posBuf, sizeof(posBuf));
  formatMs(dur, durBuf, sizeof(durBuf));
  renderer.drawText(UI_12_FONT_ID, barX, barY + 13, posBuf);
  const int durW = renderer.getTextWidth(UI_12_FONT_ID, durBuf);
  renderer.drawText(UI_12_FONT_ID, barX + barW - durW, barY + 13, durBuf);
  y = barY + 13 + lineH12 + gap3;

  // Transport row: pure icons, no surrounding square boxes.
  const int spacing = std::min(116, contentW * 28 / 100);
  prevBtnRect_ = Rect(centerX - spacing - 34, y, 68, transportH);
  nextBtnRect_ = Rect(centerX + spacing - 34, y, 68, transportH);
  playBtnRect_ = Rect(centerX - transportH / 2, y, transportH, transportH);
  const int cy = y + transportH / 2;

  // Prev |◀ : vertical bar at left, triangle tip pointing LEFT toward the bar.
  {
    const int pcx = centerX - spacing;
    renderer.fillRect(pcx - 18, cy - 16, 5, 32, true);
    for (int dy = -15; dy <= 15; ++dy) {
      const int w = 20 - (std::abs(dy) * 20) / 15;
      renderer.fillRect((pcx - 7) + 20 - w, cy + dy, w, 1, true);
    }
  }
  // Next ▶| : triangle tip pointing RIGHT toward the vertical bar on the right.
  {
    const int ncx = centerX + spacing;
    for (int dy = -15; dy <= 15; ++dy) {
      const int w = 20 - (std::abs(dy) * 20) / 15;
      renderer.fillRect((ncx + 7) - w, cy + dy, w, 1, true);
    }
    renderer.fillRect(ncx + 13, cy - 16, 5, 32, true);
  }

  // Center play/pause circle
  drawCircleRing(renderer, centerX, cy, transportH / 2 - 3, 3);
  const bool playing = (snap.state == miplay::PlayState::Playing);
  if (playing) {
    renderer.fillRect(centerX - 10, cy - 14, 6, 28, true);
    renderer.fillRect(centerX + 4, cy - 14, 6, 28, true);
  } else {
    drawTriangle(renderer, centerX + 14, cy, 16, 1, true);
  }
  y += transportH + gap4;

  // Slim volume slider row (indicator + touch halves, physical Up/Down on buttons).
  const int labelW = renderer.getTextWidth(UI_12_FONT_ID, tr(STR_MIPLAY_VOLUME));
  char volPct[12];
  snprintf(volPct, sizeof(volPct), "%u%%", static_cast<unsigned>(snap.volume));
  const int pctW = renderer.getTextWidth(UI_12_FONT_ID, volPct);
  const int rowX = centerX - contentW / 2;
  const int sliderX = rowX + labelW + 14;
  const int sliderW = std::max(40, contentW - labelW - pctW - 28);
  volumeSliderRect_ = Rect(sliderX - 6, y - 8, sliderW + 12, 28);
  renderer.drawText(UI_12_FONT_ID, rowX, y, tr(STR_MIPLAY_VOLUME));
  const int trackY = y + lineH12 / 2 - 1;
  renderer.fillRect(sliderX, trackY, sliderW, 2, true);
  const int knobX = sliderX + (sliderW - 4) * static_cast<int>(snap.volume) / 100;
  renderer.fillRect(knobX, trackY - 6, 4, 14, true);
  renderer.drawText(UI_12_FONT_ID, sliderX + sliderW + 12, y, volPct);

  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), tr(STR_MIPLAY_PLAYPAUSE), tr(STR_MIPLAY_PREV), tr(STR_MIPLAY_NEXT));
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
