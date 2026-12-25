#pragma once

#include <cstdint>

#include <string>
#include <vector>

// Client for two self-hosted backend flavors:
//
//  1. fanqie-api-collection (https://github.com/Maicy0609/fanqie-api-collection)
//     - Rust service, Bearer token required, shelf comes from a logged-in
//       Tomato account cookie held by the service.
//     - server.txt: line 1 base URL, line 2 token.
//
//  2. FQWeb (https://github.com/yanygm/FQWeb, fanqie_backend.py) - single-file
//     Python proxy, no auth. Shelf is substituted by the discovery (hot books)
//     endpoint since it holds no account.
//     - server.txt: line 1 base URL only (line 2 blank / omitted).
//
//  3. Direct (no server at all) - the device talks to fanqienovel.com itself
//     with a signed web client (fanqie/FanqieDirect.h) and the QR session
//     cookie (fanqie/FanqieLogin.h). server.txt absent -> Direct mode.
//
// The device stores no Tomato account credentials beyond the QR session
// cookie. Parsing is deliberately
// loose: payloads mirror upstream Tomato whose nesting shifts over time, so we
// scan key/value pairs instead of pinning exact JSON paths.
namespace fanqie {

enum class Mode : uint8_t {
  Collection,  // fanqie-api-collection (Bearer token)
  Fqweb,       // FQWeb fanqie_backend.py (no auth)
  Direct,      // fanqienovel.com web API + on-device QR session
};

struct Config {
  char baseUrl[128] = {};
  char token[96] = {};
  Mode mode = Mode::Fqweb;
  bool valid = false;
};

// Reads /.crosspoint/fanqie/server.txt from the SD card: line 1 is the base
// URL (e.g. http://192.168.1.10:18921), line 2 is the API token (leave empty
// for an FQWeb backend). Blank lines and lines starting with '#' are ignored.
bool loadConfig(Config& out);

struct ShelfBook {
  char bookId[16] = {};
  char title[48] = {};
  char author[32] = {};
};

struct TocItem {
  char itemId[16] = {};
  char title[48] = {};
};

enum class Error : uint8_t {
  Ok,
  NoWifi,
  Network,
  Http,
  Protocol,
  TooLarge,
  NotLoggedIn,
};

const char* errorText(Error e);

Error fetchShelf(const Config& cfg, std::vector<ShelfBook>& out);
Error fetchDirectory(const Config& cfg, const char* bookId, std::vector<TocItem>& out);
// Fetches one chapter; `text` receives the plain-text paragraphs separated by
// '\n' (HTML stripped).
Error fetchChapter(const Config& cfg, const char* itemId, const char* bookId, std::string& title,
                   std::string& text);

}  // namespace fanqie
