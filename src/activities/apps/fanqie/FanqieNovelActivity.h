#pragma once

#include <BoardConfig.h>

#include <string>
#include <vector>

#include "activities/UiListActivity.h"
#include "services/FanqieApi.h"

// Tomato Novel (番茄小说) client.
//
// Two operating modes:
//  - Proxy: a self-hosted fanqie-api-collection / FQWeb service configured in
//    /.crosspoint/fanqie/server.txt (base URL + optional Bearer token).
//  - Direct (default, no config file): the device talks to fanqienovel.com
//    itself. A QR login activity obtains the session cookie for bookshelf
//    sync; keyword search and free-chapter downloads work without login.
//
// Downloads chapters into a plain UTF-8 TXT (one "第N章 <title>" heading per
// chapter so the built-in TXT reader index works) and hands the file to the
// standard reader.
class FanqieNovelActivity final : public UiListActivity {
 public:
  FanqieNovelActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : UiListActivity("FanqieNovel", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;

 private:
  enum class State : uint8_t {
    DirectHome,      // direct mode: sync / login / search menu
    NeedConfig,      // no server.txt on the SD card
    NeedWifi,        // deciding how to get online
    ConnectingWifi,  // STA association in progress
    LoadingShelf,    // shelf request pending
    Searching,       // keyword search pending (direct mode)
    ShelfList,       // account shelf rows (or search results)
    BookMenu,        // download / read options for one book
    LoadingToc,      // directory request pending
    Downloading,     // chapter loop in progress
    Error,           // terminal error text
  };

  enum class MenuAction : uint8_t {
    SyncShelf,
    QrLogin,
    Search,
    DownloadFirst20,
    DownloadWhole,
    Resume,
    ReadDownloaded,
  };

  int listCount() const override;
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onBackButton() override;
  void drawChrome() override;
  void drawFooter() override;

  void rebuildRows();

  void beginNetwork();
  void openWifiPicker();
  void startShelfLoad();
  void startQrLogin();
  void startSearch();
  void startDownload(bool wholeBook, bool resume = false);
  void finishWithReader();
  void setError(const char* text);
  Rect contentRect() const;
  void drawStatusText(const char* text) const;

  State state_ = State::NeedConfig;
  fanqie::Config cfg_{};
  std::vector<fanqie::ShelfBook> shelf_;
  std::vector<fanqie::TocItem> toc_;
  fanqie::ShelfBook curBook_{};
  int selectedBook_ = -1;
  int downloadedCount_ = 0;  // per current book (meta)
  bool txtExists_ = false;
  std::string searchQuery_;
  unsigned long searchAtMs_ = 0;

  int downloadTotal_ = 0;
  int downloadNext_ = 0;
  bool pendingWholeBook_ = false;
  bool resumeFromMeta_ = false;
  int chapterRetryLeft_ = 1;
  std::string lastChapterTitle_;

  bool fetchPending_ = false;
  bool tocPending_ = false;
  unsigned long fetchAtMs_ = 0;
  unsigned long tocFetchAtMs_ = 0;
  unsigned long chapterDelayUntilMs_ = 0;
  unsigned long wifiStartMs_ = 0;
  std::string errorText_;

  std::vector<freeink::ui::ListItem> rowItems_;
  std::vector<MenuAction> rowActions_;
};
