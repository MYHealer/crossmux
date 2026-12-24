#include "MiPlayActivity.h"

#if defined(CROSSMUX_CAP_MIPLAY) && CROSSMUX_CAP_MIPLAY

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <MiPlay.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include "NetworkStartup.h"
#include "WifiCredentialStore.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "services/AirKanRemote.h"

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

}  // namespace

void MiPlayActivity::onEnter() {
  Activity::onEnter();
  menuRow_ = 0;
  noticeStrId_ = StrId::STR_NONE_OPT;
  lastRenderMs_ = 0;
  lastPosBucket_ = UINT64_MAX;
  lastTitle_[0] = '\0';
  lastArtist_[0] = '\0';
  lastState_ = -1;

  // Open MiPlay like opening a radio app: start listening right away.
  beginStartMiPlay();
  requestUpdate();
}

void MiPlayActivity::onExit() {
  // Music and AirKan deliberately keep running in the background so the user
  // can read a book while listening to phone audio (and turn pages via AirKan).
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
  // Desktop simulator: MiPlay provides a demo track without Wi-Fi hardware.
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

  // Connect to the last used (or first saved) Wi-Fi network without blocking loop().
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

void MiPlayActivity::activateRow(const int row) {
  menuRow_ = (row % kMenuRows + kMenuRows) % kMenuRows;
  switch (menuRow_) {
    case 0:
      if (miplay::running()) {
        miplay::stop();
        wifiConnecting_ = false;
        noticeStrId_ = StrId::STR_NONE_OPT;
      } else {
        beginStartMiPlay();
        return;
      }
      break;
    case 1:
      if (miplay::running()) miplay::togglePlayPause();
      break;
    case 2:
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
      if (airkan_remote::running()) {
        airkan_remote::setEnabled(false, &renderer);
      } else {
        // Enables AirKan and joins saved Wi-Fi STA automatically if needed.
        airkan_remote::setEnabled(true, &renderer);
      }
#endif
      break;
    default:
      break;
  }
  requestUpdate();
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
  if (mappedInput.wasReleased(Button::Up)) {
    menuRow_ = (menuRow_ + kMenuRows - 1) % kMenuRows;
    dirty = true;
  }
  if (mappedInput.wasReleased(Button::Down)) {
    menuRow_ = (menuRow_ + 1) % kMenuRows;
    dirty = true;
  }
  if (mappedInput.wasReleased(Button::Confirm)) {
    activateRow(menuRow_);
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
  if (mappedInput.wasReleased(Button::PageBack)) {
    miplay::adjustVolume(-5);
    dirty = true;
  }
  if (mappedInput.wasReleased(Button::PageForward)) {
    miplay::adjustVolume(5);
    dirty = true;
  }

  int tx = 0, ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    for (int i = 0; i < kMenuRows; ++i) {
      if (hitRect(menuRowRect_[i], tx, ty)) {
        activateRow(i);
        dirty = true;
        break;
      }
    }
    if (hitRect(volMinusRect_, tx, ty)) {
      miplay::adjustVolume(-5);
      dirty = true;
    } else if (hitRect(volPlusRect_, tx, ty)) {
      miplay::adjustVolume(5);
      dirty = true;
    }
  }

  const auto snap = miplay::snapshot();
#if defined(CROSSMUX_CAP_AIRKAN) && CROSSMUX_CAP_AIRKAN
  const bool akRunning = airkan_remote::running();
  const bool akLinked = airkan_remote::connected();
#else
  const bool akRunning = false;
  const bool akLinked = false;
#endif
  // Update progress position on screen only every ~5 s (or on big seek jumps) to spare the panel.
  const uint64_t posBucket = snap.positionMs / 5000ULL;

  const bool stateChanged =
      strcmp(lastTitle_, snap.title) != 0 || strcmp(lastArtist_, snap.artist) != 0 || lastState_ != static_cast<int>(snap.state) ||
      lastVolume_ != static_cast<int>(snap.volume) || lastPosBucket_ != posBucket || lastRunning_ != snap.running ||
      lastConnected_ != snap.connected || lastMediaActive_ != snap.mediaActive || lastAirkanRunning_ != akRunning ||
      lastAirkanLinked_ != akLinked || lastWifiConnected_ != snap.wifiConnected || lastConnecting_ != wifiConnecting_ ||
      lastState_ < 0;

  if (dirty || stateChanged) {
    const uint32_t now = millis();
    if (dirty || lastRenderMs_ == 0 || now - lastRenderMs_ >= kEinkMinRefreshIntervalMs) {
      lastRenderMs_ = now;
      snprintf(lastTitle_, sizeof(lastTitle_), "%s", snap.title);
      snprintf(lastArtist_, sizeof(lastArtist_), "%s", snap.artist);
      lastState_ = static_cast<int>(snap.state);
      lastVolume_ = static_cast<int>(snap.volume);
      lastPosBucket_ = posBucket;
      lastRunning_ = snap.running;
      lastConnected_ = snap.connected;
      lastMediaActive_ = snap.mediaActive;
      lastAirkanRunning_ = akRunning;
      lastAirkanLinked_ = akLinked;
      lastWifiConnected_ = snap.wifiConnected;
      lastConnecting_ = wifiConnecting_;
      requestUpdate();
    }
  }
}

void MiPlayActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const Rect header = UITheme::getInstance().getHeaderRect(renderer, true, false);
  const Rect content{safe.x + metrics.contentSidePadding, header.y + header.height + metrics.verticalSpacing,
                     std::max(1, safe.width - metrics.contentSidePadding * 2),
                     std::max(1, safe.y + safe.height - (header.y + header.height + metrics.verticalSpacing))};

  const auto snap = miplay::snapshot();

  renderer.clearScreen();
  GUI.drawHeader(renderer, header, tr(STR_MIPLAY_TITLE));

  // Status card: Wi-Fi / IP, MiPlay state, AirKan state.
  const int pad = 12;
  const int lineH = std::max(18, renderer.getLineHeight(UI_12_FONT_ID));
  const int statusH = lineH * 3 + pad * 2;
  renderer.drawRect(content.x, content.y, content.width, statusH, 2, true);

  char wifiLine[128];
  if (snap.wifiConnected || snap.ssid[0]) {
    snprintf(wifiLine, sizeof(wifiLine), "Wi-Fi: %.32s  %s", snap.ssid[0] ? snap.ssid : "STA", snap.ip);
  } else {
    snprintf(wifiLine, sizeof(wifiLine), "%s", tr(STR_MIPLAY_WIFI_CONNECTING));
  }
  renderer.drawText(UI_12_FONT_ID, content.x + pad, content.y + pad,
                    renderer.truncatedText(UI_12_FONT_ID, wifiLine, content.width - pad * 2).c_str());

  const char* stateText = tr(STR_MIPLAY_STATUS_OFF);
  if (wifiConnecting_) stateText = tr(STR_MIPLAY_WIFI_CONNECTING);
  else if (snap.running && snap.connected) stateText = tr(STR_MIPLAY_STATUS_LINKED);
  else if (snap.running) stateText = tr(STR_MIPLAY_STATUS_WAITING);
  renderer.drawText(UI_12_FONT_ID, content.x + pad, content.y + pad + lineH,
                    renderer.truncatedText(UI_12_FONT_ID, stateText, content.width - pad * 2).c_str());

  char akLine[96];
  if (airkan_remote::connected()) {
    snprintf(akLine, sizeof(akLine), "AirKan: %s", tr(STR_MIPLAY_AIRKAN_LINKED));
  } else if (airkan_remote::running()) {
    snprintf(akLine, sizeof(akLine), "AirKan: %s", tr(STR_MIPLAY_AIRKAN_LISTENING));
  } else {
    snprintf(akLine, sizeof(akLine), "AirKan: %s", tr(STR_MIPLAY_OFF));
  }
  renderer.drawText(UI_12_FONT_ID, content.x + pad, content.y + pad + lineH * 2,
                    renderer.truncatedText(UI_12_FONT_ID, akLine, content.width - pad * 2).c_str());

  int y = content.y + statusH + metrics.verticalSpacing;

  // Track card.
  const int trackH = lineH * 2 + pad * 2;
  renderer.drawRect(content.x, y, content.width, trackH, 2, true);
  const std::string title = snap.title[0] ? renderer.truncatedText(NOTOSANS_16_FONT_ID, snap.title, content.width - pad * 2)
                                          : std::string(renderer.truncatedText(NOTOSANS_16_FONT_ID, tr(STR_MIPLAY_NO_TRACK),
                                                                              content.width - pad * 2));
  renderer.drawText(NOTOSANS_16_FONT_ID, content.x + pad, y + pad - 2, title.c_str(), true, EpdFontFamily::BOLD);

  std::string sub;
  if (snap.artist[0] && snap.album[0]) sub = std::string(snap.artist) + " - " + snap.album;
  else if (snap.artist[0]) sub = snap.artist;
  else sub = tr(STR_MIPLAY_STOPPED);
  renderer.drawText(UI_12_FONT_ID, content.x + pad, y + pad + lineH + 2,
                    renderer.truncatedText(UI_12_FONT_ID, sub.c_str(), content.width - pad * 2).c_str());
  y += trackH + 8;

  // Progress bar + time labels.
  const int barH = 12;
  renderer.drawRect(content.x, y, content.width, barH, 2, true);
  if (snap.durationMs > 0 && snap.positionMs > 0) {
    const uint32_t w = static_cast<uint32_t>((content.width - 4) * std::min<uint64_t>(snap.positionMs, snap.durationMs) /
                                             snap.durationMs);
    if (w > 0) renderer.fillRect(content.x + 2, y + 2, static_cast<int>(w), barH - 4, true);
  }
  char posStr[16], durStr[16];
  formatMs(snap.positionMs, posStr, sizeof(posStr));
  formatMs(snap.durationMs, durStr, sizeof(durStr));
  char timeLine[40];
  snprintf(timeLine, sizeof(timeLine), "%s / %s", posStr, durStr);
  renderer.drawText(UI_12_FONT_ID, content.x, y + barH + 4, timeLine);

  // Volume on the right of time line with [-] [+] touch targets.
  char volBuf[32];
  snprintf(volBuf, sizeof(volBuf), "%s: %u%%", tr(STR_MIPLAY_VOLUME), static_cast<unsigned>(snap.volume));
  const int volTextW = renderer.getTextWidth(UI_12_FONT_ID, volBuf);
  const int btnW = 34;
  volPlusRect_ = Rect{content.x + content.width - btnW, y + barH + 2, btnW, lineH + 6};
  renderer.drawRect(volPlusRect_.x, volPlusRect_.y, volPlusRect_.width, volPlusRect_.height, 1, true);
  renderer.drawText(UI_12_FONT_ID, volPlusRect_.x + 10, volPlusRect_.y + 2, "+");
  renderer.drawText(UI_12_FONT_ID, volPlusRect_.x - 6 - volTextW, volPlusRect_.y + 2, volBuf);
  volMinusRect_ = Rect{volPlusRect_.x - 12 - volTextW - btnW, volPlusRect_.y, btnW, lineH + 6};
  renderer.drawText(UI_12_FONT_ID, volMinusRect_.x + 11, volMinusRect_.y + 2, "-");
  renderer.drawRect(volMinusRect_.x, volMinusRect_.y, volMinusRect_.width, volMinusRect_.height, 1, true);
  y += barH + lineH + 16;

  // Notice banner (e.g. MiShare conflict).
  if (noticeStrId_ != StrId::STR_NONE_OPT) {
    renderer.drawRect(content.x, y, content.width, lineH + 12, 2, true);
    renderer.drawText(UI_12_FONT_ID, content.x + 10, y + 6,
                      renderer.truncatedText(UI_12_FONT_ID, I18N.get(noticeStrId_), content.width - 20)
                          .c_str());
    y += lineH + 20;
  }

  // Three selectable action rows (physical Up/Down + Confirm, or touch).
  const char* rowLabels[kMenuRows] = {nullptr, tr(STR_MIPLAY_PLAYPAUSE), tr(STR_MIPLAY_AIRKAN)};
  char row0Buf[96];
  snprintf(row0Buf, sizeof(row0Buf), "%s", miplay::running() ? tr(STR_MIPLAY_STOP) : tr(STR_MIPLAY_START));
  rowLabels[0] = row0Buf;

  const int rowH = std::min(56, std::max(40, (content.y + content.height - y - 8) / kMenuRows - 6));
  const int gap = 8;
  for (int i = 0; i < kMenuRows; ++i) {
    const Rect r{content.x, y, content.width, rowH};
    menuRowRect_[i] = r;
    if (i == menuRow_) {
      renderer.fillRect(r.x, r.y, r.width, r.height, true);
    } else {
      renderer.drawRect(r.x, r.y, r.width, r.height, 2, true);
    }
    const bool black = (i != menuRow_);
    renderer.drawText(UI_12_FONT_ID, r.x + 12, r.y + (r.height - lineH) / 2 - 2, rowLabels[i], black,
                      EpdFontFamily::BOLD);
    if (i == 1 && miplay::running()) {
      const char* st = (snap.state == miplay::PlayState::Playing)
                           ? tr(STR_MIPLAY_PLAYING)
                           : (snap.state == miplay::PlayState::Paused ? tr(STR_MIPLAY_PAUSED) : tr(STR_MIPLAY_STOPPED));
      const int sw = renderer.getTextWidth(UI_12_FONT_ID, st, EpdFontFamily::BOLD);
      renderer.drawText(UI_12_FONT_ID, r.x + r.width - sw - 12, r.y + (r.height - lineH) / 2 - 2, st, black,
                        EpdFontFamily::BOLD);
    } else if (i == 2) {
      const char* st = airkan_remote::running() ? tr(STR_MIPLAY_ON) : tr(STR_MIPLAY_OFF);
      const int sw = renderer.getTextWidth(UI_12_FONT_ID, st, EpdFontFamily::BOLD);
      renderer.drawText(UI_12_FONT_ID, r.x + r.width - sw - 12, r.y + (r.height - lineH) / 2 - 2, st, black,
                        EpdFontFamily::BOLD);
    }
    y += rowH + gap;
  }

  // Bottom physical button hints (Back keeps music playing in background).
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_MIPLAY_PREV), tr(STR_MIPLAY_NEXT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // CROSSMUX_CAP_MIPLAY
