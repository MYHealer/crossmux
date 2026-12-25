#include "FanqieNovelActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "FanqieLoginActivity.h"
#include "MappedInputManager.h"
#include "NetworkStartup.h"
#include "WifiCredentialStore.h"
#include "activities/ActivityManager.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "services/fanqie/FanqieDirect.h"
#include "services/fanqie/FanqieLogin.h"

namespace fui = freeink::ui;

namespace {

constexpr const char* kBooksDir = "/.crosspoint/fanqie/books";
constexpr long kResumeDelayMs = 350;
constexpr unsigned long kWifiTimeoutMs = 20000;

std::string bookTxtPath(const char* bookId) { return std::string(kBooksDir) + "/" + bookId + ".txt"; }

std::string bookMetaPath(const char* bookId) { return std::string(kBooksDir) + "/" + bookId + ".meta"; }

// meta format: line 1 "downloaded=<n>", line 2 = book title (rest of file).
int readMeta(const std::string& metaPath, std::string& titleOut) {
  titleOut.clear();
  const String content = Storage.readFile(metaPath.c_str());
  if (content.length() == 0) return 0;
  const std::string all(content.c_str());
  const size_t nl = all.find('\n');
  const std::string firstLine = all.substr(0, nl == std::string::npos ? all.size() : nl);
  int downloaded = 0;
  if (firstLine.compare(0, 11, "downloaded=") == 0) downloaded = atoi(firstLine.c_str() + 11);
  if (nl != std::string::npos) {
    std::string title = all.substr(nl + 1);
    while (!title.empty() && (title.back() == '\r' || title.back() == '\n')) title.pop_back();
    titleOut = title;
  }
  return downloaded;
}

void writeMeta(const std::string& metaPath, int downloaded, const std::string& title) {
  char buf[192];
  snprintf(buf, sizeof(buf), "downloaded=%d\n%.96s\n", downloaded, title.c_str());
  Storage.writeFile(metaPath.c_str(), String(buf));
}

}  // namespace

void FanqieNovelActivity::onEnter() {
  UiListActivity::onEnter();
  if (!fanqie::loadConfig(cfg_)) {
    // No server.txt: talk to fanqienovel.com directly (QR login + search).
    cfg_ = fanqie::Config{};
    cfg_.mode = fanqie::Mode::Direct;
    cfg_.valid = true;
    state_ = State::DirectHome;
    rebuildRows();
    requestUpdate();
    return;
  }
  state_ = State::NeedWifi;
  requestUpdate();
}

Rect FanqieNovelActivity::contentRect() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  Rect content = pageContentRect();
  content.y += static_cast<int>(metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing);
  content.height -= static_cast<int>(metrics.topPadding + metrics.headerHeight + metrics.buttonHintsHeight +
                                     metrics.verticalSpacing * 2);
  if (content.height < 40) content.height = 40;
  return content;
}

void FanqieNovelActivity::drawStatusText(const char* text) const {
  const Rect content = contentRect();
  UITheme::drawCenteredWrappedText(renderer, content, UI_12_FONT_ID, text, 4);
}

void FanqieNovelActivity::drawChrome() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  drawPageHeader(Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.headerHeight}, tr(STR_APP_TOMATO));
}

void FanqieNovelActivity::drawFooter() {
  if (state_ == State::DirectHome || state_ == State::ShelfList || state_ == State::BookMenu) {
    const auto labels = mainTabButtonLabels(tr(STR_BACK), tr(STR_SELECT), listCount() > 1);
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    return;
  }
  GUI.drawButtonHints(renderer, tr(STR_BACK), "", "", "");
}

int FanqieNovelActivity::listCount() const {
  switch (state_) {
    case State::DirectHome:
    case State::BookMenu:
      return static_cast<int>(rowActions_.size());
    case State::ShelfList:
      return static_cast<int>(shelf_.size());
    default:
      return 0;
  }
}

void FanqieNovelActivity::rebuildRows() {
  rowItems_.clear();
  rowActions_.clear();
  const auto addRow = [this](MenuAction action, const char* label) {
    fui::ListItem item;
    item.label = label;
    item.actionValue = static_cast<int16_t>(rowActions_.size());
    rowItems_.push_back(item);
    rowActions_.push_back(action);
  };
  if (state_ == State::DirectHome) {
    if (fanqie::login::hasSession()) addRow(MenuAction::SyncShelf, tr(STR_TOMATO_SYNC_SHELF));
    addRow(MenuAction::QrLogin, tr(STR_TOMATO_QR_LOGIN));
    addRow(MenuAction::Search, tr(STR_TOMATO_SEARCH));
    return;
  }
  if (state_ == State::ShelfList) {
    for (const fanqie::ShelfBook& book : shelf_) {
      fui::ListItem item;
      item.label = book.title;
      item.subtitle = book.author;
      item.actionValue = static_cast<int16_t>(rowItems_.size());
      rowItems_.push_back(item);
    }
    return;
  }
  if (state_ == State::BookMenu) {
    if (downloadedCount_ > 0 && txtExists_) addRow(MenuAction::ReadDownloaded, tr(STR_TOMATO_READ_DOWNLOADED));
    if (downloadedCount_ > 0) {
      char label[96];
      snprintf(label, sizeof(label), tr(STR_TOMATO_RESUME_FMT), downloadedCount_);
      addRow(MenuAction::Resume, label);
    }
    addRow(MenuAction::DownloadFirst20, tr(STR_TOMATO_DOWNLOAD_FIRST));
    addRow(MenuAction::DownloadWhole, tr(STR_TOMATO_DOWNLOAD_WHOLE));
  }
}

void FanqieNovelActivity::buildScreen(UiScreen& screen) {
  if (state_ == State::DirectHome || state_ == State::ShelfList || state_ == State::BookMenu) {
    const auto& metrics = UITheme::getInstance().getMetrics();
    screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                  static_cast<int16_t>(metrics.buttonHintsHeight), 0});
    screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));
    fui::ListProps props;
    props.items = rowItems_.data();
    props.count = static_cast<uint16_t>(rowItems_.size());
    props.action = ACTION_ROW;
    props.inputMask = fui::InputTouch;
    props.subtitleText = screen.theme().smallText;
    props.subtitleText.maxLines = 1;
    syncListViewport(screen, props);
    screen.list(props);
    return;
  }

  switch (state_) {
    case State::NeedConfig:
      drawStatusText(tr(STR_TOMATO_NO_CONFIG));
      break;
    case State::NeedWifi:
    case State::ConnectingWifi:
      drawStatusText(tr(STR_TOMATO_CONNECTING));
      break;
    case State::LoadingShelf:
      drawStatusText(tr(STR_TOMATO_LOADING_SHELF));
      break;
    case State::LoadingToc:
      drawStatusText(tr(STR_TOMATO_LOADING_TOC));
      break;
    case State::Searching:
      drawStatusText(tr(STR_TOMATO_SEARCHING));
      break;
    case State::Downloading: {
      const Rect content = contentRect();
      char line[192];
      snprintf(line, sizeof(line), tr(STR_TOMATO_DOWNLOADING_FMT), curBook_.title,
               std::min(downloadNext_, downloadTotal_), downloadTotal_);
      UITheme::drawCenteredWrappedText(renderer, content, UI_12_FONT_ID, line, 2);
      const int titleLine = renderer.getLineHeight(UI_12_FONT_ID);
      const int bodyY = content.y + titleLine * 4;
      UITheme::drawCenteredWrappedText(renderer,
                                       Rect{content.x, bodyY, content.width, renderer.getLineHeight(UI_10_FONT_ID) * 2},
                                       UI_10_FONT_ID, lastChapterTitle_.c_str(), 2);
      const int barW = content.width - 24;
      const int barX = content.x + 12;
      const int barY = content.y + content.height - 12;
      renderer.fillRect(barX, barY, barW, 3, true);
      if (downloadTotal_ > 0 && downloadNext_ > 0) {
        const int fillW =
            std::min(barW, static_cast<int>((static_cast<int64_t>(barW) * downloadNext_) / downloadTotal_));
        renderer.fillRect(barX, barY, fillW, 3, false);
      }
      break;
    }
    case State::Error:
      drawStatusText(errorText_.c_str());
      break;
    default:
      break;
  }
}

void FanqieNovelActivity::beginNetwork() {
#if defined(ESP_PLATFORM)
  if (WiFi.status() == WL_CONNECTED) {
    startShelfLoad();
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
    setError(tr(STR_TOMATO_NEED_WIFI));
    return;
  }
  WiFi.persistent(false);
  if (cred->password.empty()) {
    WiFi.begin(cred->ssid.c_str());
  } else {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  }
  state_ = State::ConnectingWifi;
  wifiStartMs_ = millis();
  requestUpdate();
#else
  startShelfLoad();
#endif
}

void FanqieNovelActivity::openWifiPicker() {
  auto activity = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput, /*autoConnect=*/false);
  if (!activity) return;
  startActivityForResult(std::move(activity), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
#if defined(ESP_PLATFORM)
    if (WiFi.status() == WL_CONNECTED) {
      startShelfLoad();
    } else {
      setError(tr(STR_TOMATO_NEED_WIFI));
    }
#else
    startShelfLoad();
#endif
  });
}

void FanqieNovelActivity::startShelfLoad() {
  state_ = State::LoadingShelf;
  fetchPending_ = true;
  fetchAtMs_ = millis() + kResumeDelayMs;
  requestUpdate();
}

void FanqieNovelActivity::startQrLogin() {
  app.clearTapFlash();
  auto activity = makeUniqueNoThrow<FanqieLoginActivity>(renderer, mappedInput);
  if (!activity) return;
  startActivityForResult(std::move(activity), [this](const ActivityResult& result) {
    if (!result.isCancelled && fanqie::login::hasSession()) {
      startShelfLoad();
    } else {
      requestUpdate();
    }
  });
}

void FanqieNovelActivity::startSearch() {
  app.clearTapFlash();
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_TOMATO_SEARCH), "", 32);
  if (!keyboard) return;
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    searchQuery_ = std::get<KeyboardResult>(result.data).text;
    if (searchQuery_.empty()) {
      requestUpdate();
      return;
    }
    state_ = State::Searching;
    searchAtMs_ = millis() + kResumeDelayMs;
    requestUpdate();
  });
}

void FanqieNovelActivity::activateIndex(const int index) {
  app.clearTapFlash();
  nav.selected = index;
  if (state_ == State::DirectHome) {
    if (index < 0 || index >= static_cast<int>(rowActions_.size())) return;
    switch (rowActions_[index]) {
      case MenuAction::SyncShelf:
        startShelfLoad();
        return;
      case MenuAction::QrLogin:
        startQrLogin();
        return;
      case MenuAction::Search:
        startSearch();
        return;
      default:
        return;
    }
  }
  if (state_ == State::ShelfList) {
    if (index < 0 || index >= static_cast<int>(shelf_.size())) return;
    selectedBook_ = index;
    curBook_ = shelf_[index];
    downloadedCount_ = readMeta(bookMetaPath(curBook_.bookId), lastChapterTitle_);
    txtExists_ = Storage.exists(bookTxtPath(curBook_.bookId).c_str());
    nav.selected = 0;
    state_ = State::BookMenu;
    rebuildRows();
    requestUpdate();
    return;
  }
  if (state_ == State::BookMenu) {
    if (index < 0 || index >= static_cast<int>(rowActions_.size())) return;
    switch (rowActions_[index]) {
      case MenuAction::ReadDownloaded:
        finishWithReader();
        return;
      case MenuAction::DownloadFirst20:
        startDownload(false);
        return;
      case MenuAction::DownloadWhole:
        startDownload(true);
        return;
      case MenuAction::Resume:
        startDownload(true, /*resume=*/true);
        return;
      default:
        return;
    }
  }
}

void FanqieNovelActivity::onBackButton() {
  switch (state_) {
    case State::DirectHome:
      finish();
      return;
    case State::Searching:
      state_ = State::DirectHome;
      rebuildRows();
      requestUpdate();
      return;
    case State::BookMenu:
    case State::LoadingToc:
    case State::Error:
      if (selectedBook_ >= 0 && !shelf_.empty()) {
        state_ = State::ShelfList;
        nav.selected = std::min(selectedBook_, static_cast<int>(shelf_.size()) - 1);
        rebuildRows();
        requestUpdate();
        return;
      }
      finish();
      return;
    case State::Downloading:
      // Interrupt: keep what is already on the SD card; meta stays at N.
      state_ = State::BookMenu;
      rebuildRows();
      requestUpdate();
      return;
    case State::ShelfList:
      finish();
      return;
    default:
      finish();
      return;
  }
}

void FanqieNovelActivity::setError(const char* text) {
  state_ = State::Error;
  errorText_ = text;
  requestUpdate();
}

void FanqieNovelActivity::finishWithReader() {
  const std::string path = bookTxtPath(curBook_.bookId);
  app.clearTapFlash();
  activityManager.goToReader(path);
}

void FanqieNovelActivity::startDownload(bool wholeBook, bool resume) {
  pendingWholeBook_ = wholeBook;
  resumeFromMeta_ = resume;
  state_ = State::LoadingToc;
  tocPending_ = true;
  tocFetchAtMs_ = millis() + kResumeDelayMs;
  requestUpdate();
}

void FanqieNovelActivity::loop() {
  if (state_ == State::NeedWifi) {
    beginNetwork();
    return;
  }

  if (state_ == State::ConnectingWifi) {
#if defined(ESP_PLATFORM)
    if (WiFi.status() == WL_CONNECTED) {
      startShelfLoad();
    } else if (millis() - wifiStartMs_ > kWifiTimeoutMs) {
      setError(tr(STR_TOMATO_NEED_WIFI));
    }
#else
    startShelfLoad();
#endif
    return;
  }

  if (state_ == State::Searching) {
    if (static_cast<long>(millis() - searchAtMs_) < 0) return;
    shelf_.clear();
    const fanqie::Error err = fanqie::direct::search(searchQuery_.c_str(), shelf_);
    if (err != fanqie::Error::Ok || shelf_.empty()) {
      setError(fanqie::errorText(err == fanqie::Error::Ok ? fanqie::Error::Protocol : err));
      return;
    }
    state_ = State::ShelfList;
    nav.selected = 0;
    rebuildRows();
    requestUpdate();
    return;
  }

  if (fetchPending_ && state_ == State::LoadingShelf && static_cast<long>(millis() - fetchAtMs_) >= 0) {
    fetchPending_ = false;
    shelf_.clear();
    const fanqie::Error err = fanqie::fetchShelf(cfg_, shelf_);
    if (err != fanqie::Error::Ok) {
      LOG_INF("FANQIE", "shelf fetch failed: %s", fanqie::errorText(err));
      setError(fanqie::errorText(err));
    } else {
      state_ = State::ShelfList;
      nav.selected = 0;
      rebuildRows();
      requestUpdate();
    }
    return;
  }

  if (tocPending_ && state_ == State::LoadingToc && static_cast<long>(millis() - tocFetchAtMs_) >= 0) {
    tocPending_ = false;
    toc_.clear();
    const fanqie::Error err = fanqie::fetchDirectory(cfg_, curBook_.bookId, toc_);
    if (err != fanqie::Error::Ok || toc_.empty()) {
      setError(fanqie::errorText(err == fanqie::Error::Ok ? fanqie::Error::Protocol : err));
      return;
    }
    Storage.ensureDirectoryExists(kBooksDir);
    if (!resumeFromMeta_) {
      downloadNext_ = 0;
      downloadTotal_ =
          pendingWholeBook_ ? static_cast<int>(toc_.size()) : std::min<int>(20, static_cast<int>(toc_.size()));
      Storage.remove(bookTxtPath(curBook_.bookId).c_str());
    } else {
      downloadNext_ = std::min(downloadedCount_, static_cast<int>(toc_.size()));
      downloadTotal_ = static_cast<int>(toc_.size());
    }
    chapterRetryLeft_ = 1;
    state_ = State::Downloading;
    requestUpdate();
    chapterDelayUntilMs_ = millis() + kResumeDelayMs;
    return;
  }

  if (state_ != State::Downloading) return;

  if (downloadNext_ >= downloadTotal_) {
    writeMeta(bookMetaPath(curBook_.bookId), downloadTotal_, curBook_.title);
    downloadedCount_ = downloadTotal_;
    txtExists_ = true;
    finishWithReader();
    return;
  }
  if (static_cast<long>(millis() - chapterDelayUntilMs_) < 0) return;

  const fanqie::TocItem& item = toc_[downloadNext_];
  std::string title;
  std::string text;
  const fanqie::Error err = fanqie::fetchChapter(cfg_, item.itemId, curBook_.bookId, title, text);
  if (err != fanqie::Error::Ok) {
    LOG_INF("FANQIE", "chapter %d failed: %s", downloadNext_, fanqie::errorText(err));
    if (chapterRetryLeft_ == 0) {
      writeMeta(bookMetaPath(curBook_.bookId), downloadNext_, curBook_.title);
      char buf[160];
      snprintf(buf, sizeof(buf), "%s (%.48s %d/%d)", fanqie::errorText(err), curBook_.title, downloadNext_,
               downloadTotal_);
      setError(buf);
      return;
    }
    --chapterRetryLeft_;
    chapterDelayUntilMs_ = millis() + 1000;
    return;
  }
  chapterRetryLeft_ = 1;
  HalFile file;
  if (Storage.openFileForWrite("FQBOOK", bookTxtPath(curBook_.bookId).c_str(), file)) {
    char heading[112];
    snprintf(heading, sizeof(heading), "\n第%d章 %s\n\n", downloadNext_ + 1, item.title);
    file.write(reinterpret_cast<const uint8_t*>(heading), strlen(heading));
    file.write(reinterpret_cast<const uint8_t*>(text.data()), text.size());
    file.write(reinterpret_cast<const uint8_t*>("\n\n"), 2);
    file.close();
  } else {
    setError("SD write failed");
    return;
  }
  lastChapterTitle_ = item.title;
  ++downloadNext_;
  writeMeta(bookMetaPath(curBook_.bookId), downloadNext_, curBook_.title);
  // Give the render pipeline a beat so the progress bar visibly moves.
  chapterDelayUntilMs_ = millis() + 120;
  requestUpdate();
}
