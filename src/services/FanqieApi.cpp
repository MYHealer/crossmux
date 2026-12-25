#include "FanqieApi.h"

#include <HalStorage.h>
#include <Logging.h>
#include <WeReadHttpClient.h>
#include <WiFi.h>

#include <cstdlib>
#include <cstring>

#include "fanqie/FanqieDirect.h"
#include "fanqie/FanqieLogin.h"
#include "fanqie/FanqieText.h"

namespace fanqie {
namespace {

constexpr const char* kConfigPath = "/.crosspoint/fanqie/server.txt";
constexpr size_t kMaxBodyBytes = 512 * 1024;
constexpr int kTimeoutMs = 20000;

std::string trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return {};
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

Error request(const Config& cfg, const char* pathAndQuery, const char* jsonBody, std::string& body) {
  if (WiFi.status() != WL_CONNECTED) return Error::NoWifi;
  std::string url = cfg.baseUrl;
  url += pathAndQuery;
  LOG_INF("FANQIE", "request %s", url.c_str());

  WeReadHttpClient::Header headers[] = {
      {"Authorization", "Bearer "},
      {"Content-Type", "application/json"},
  };
  WeReadHttpClient::RequestOptions opts;
  opts.method = jsonBody != nullptr ? "POST" : "GET";
  opts.body = jsonBody != nullptr ? reinterpret_cast<const uint8_t*>(jsonBody) : nullptr;
  opts.bodySize = jsonBody != nullptr ? strlen(jsonBody) : 0;
  if (cfg.mode == Mode::Collection) {
    // FQWeb backend expects bare GETs; only the collection service wants auth.
    static std::string auth;
    auth = "Bearer ";
    auth += cfg.token;
    headers[0].value = auth.c_str();
    opts.headers = headers;
    opts.headerCount = jsonBody != nullptr ? 2 : 1;
  } else {
    opts.headers = nullptr;
    opts.headerCount = 0;
  }
  opts.timeoutMs = kTimeoutMs;
  int status = 0;
  const WeReadHttpClient::Result result = WeReadHttpClient::request(
      url.c_str(), opts,
      [&body](const uint8_t* data, size_t len) {
        if (body.size() + len > kMaxBodyBytes) return false;
        body.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      [](const char*, const char*) {}, status);
  if (result != WeReadHttpClient::Result::Ok) return Error::Network;
  if (status < 200 || status >= 300) {
    LOG_INF("FANQIE", "HTTP status %d", status);
    return Error::Http;
  }
  return Error::Ok;
}

}  // namespace

bool loadConfig(Config& out) {
  out = Config{};
  const String content = Storage.readFile(kConfigPath);
  if (content.length() == 0) return false;
  // Lines: base URL, token. '#' comments and blank lines are skipped.
  std::string lines[2];
  int idx = 0;
  std::string cur;
  const std::string all(content.c_str());
  for (const char c : all) {
    if (c == '\n' || c == '\r') {
      const std::string t = trim(cur);
      if (!t.empty() && t[0] != '#' && idx < 2) lines[idx++] = t;
      cur.clear();
      continue;
    }
    cur += c;
  }
  if (!cur.empty()) {
    const std::string t = trim(cur);
    if (!t.empty() && t[0] != '#' && idx < 2) lines[idx++] = t;
  }
  if (lines[0].empty()) return false;
  while (lines[0].back() == '/') lines[0].pop_back();
  snprintf(out.baseUrl, sizeof(out.baseUrl), "%s", lines[0].c_str());
  snprintf(out.token, sizeof(out.token), "%s", lines[1].c_str());
  // Token present -> fanqie-api-collection; token empty -> FQWeb (no auth).
  out.mode = lines[1].empty() ? Mode::Fqweb : Mode::Collection;
  out.valid = true;
  return true;
}

const char* errorText(Error e) {
  switch (e) {
    case Error::NoWifi:
      return "no Wi-Fi";
    case Error::Network:
      return "network error";
    case Error::Http:
      return "HTTP error";
    case Error::TooLarge:
      return "response too large";
    case Error::Protocol:
      return "bad response";
    case Error::NotLoggedIn:
      return "please log in first";
    case Error::Ok:
      return "ok";
  }
  return "error";
}

Error fetchShelf(const Config& cfg, std::vector<ShelfBook>& out) {
  if (cfg.mode == Mode::Direct) {
    if (!login::hasSession()) return Error::NotLoggedIn;
    return direct::shelf(login::sessionCookie(), out);
  }
  std::string body;
  if (cfg.mode == Mode::Fqweb) {
    // FQWeb holds no account: substitute the shelf with the discovery feed
    // (official hot-list books). Keys match book_id/book_name/author_name.
    const Error err = request(cfg, "/api/v1/discovery?channel=male", nullptr, body);
    if (err != Error::Ok) return err;
  } else {
    // Account routes only accept a JSON body with an empty query string; an
    // empty "cookie" makes the service use its saved account cookie.
    const Error err =
        request(cfg, "/api/v1/account/fanqie/library", "{\"cookie\":\"\",\"resource\":\"shelf_list\"}", body);
    if (err != Error::Ok) return err;
  }
  if (body.empty()) return Error::Protocol;

  PairScanner scan(body);
  ShelfBook cur{};
  while (scan.next()) {
    const std::string& key = scan.key();
    const std::string& value = scan.value();
    if (key == "book_id" && !value.empty()) {
      if (cur.bookId[0] != '\0' && cur.title[0] != '\0') out.push_back(cur);
      cur = ShelfBook{};
      snprintf(cur.bookId, sizeof(cur.bookId), "%.*s", static_cast<int>(sizeof(cur.bookId) - 1), value.c_str());
    } else if (cur.bookId[0] != '\0') {
      if (key == "book_name" && !value.empty() && cur.title[0] == '\0') {
        snprintf(cur.title, sizeof(cur.title), "%.*s", static_cast<int>(sizeof(cur.title) - 1), value.c_str());
      } else if ((key == "author" || key == "author_name") && !value.empty() && cur.author[0] == '\0') {
        snprintf(cur.author, sizeof(cur.author), "%.*s", static_cast<int>(sizeof(cur.author) - 1), value.c_str());
      }
    }
    if (out.size() >= 100) break;
  }
  if (cur.bookId[0] != '\0' && cur.title[0] != '\0') out.push_back(cur);
  return out.empty() ? Error::Protocol : Error::Ok;
}

Error fetchDirectory(const Config& cfg, const char* bookId, std::vector<TocItem>& out) {
  if (cfg.mode == Mode::Direct) return direct::directory(bookId, out);
  std::string path = "/api/v1/books/";
  path += bookId;
  path += "/directory";
  std::string body;
  const Error err = request(cfg, path.c_str(), nullptr, body);
  if (err != Error::Ok) return err;

  PairScanner scan(body);
  TocItem cur{};
  while (scan.next()) {
    const std::string& key = scan.key();
    const std::string& value = scan.value();
    // Collection emits item_id/title; FQWeb emits itemId/chapter_title.
    const bool idKey = key == "item_id" || key == "itemId";
    const bool titleKey = key == "title" || key == "chapter_title";
    if (idKey && !value.empty()) {
      if (cur.itemId[0] != '\0') out.push_back(cur);
      cur = TocItem{};
      snprintf(cur.itemId, sizeof(cur.itemId), "%.*s", static_cast<int>(sizeof(cur.itemId) - 1), value.c_str());
    } else if (cur.itemId[0] != '\0' && titleKey && !value.empty() && cur.title[0] == '\0') {
      snprintf(cur.title, sizeof(cur.title), "%.*s", static_cast<int>(sizeof(cur.title) - 1), value.c_str());
    }
    if (out.size() >= 800) break;  // heap guard; web novels rarely exceed this
  }
  if (cur.itemId[0] != '\0') out.push_back(cur);
  return out.empty() ? Error::Protocol : Error::Ok;
}

// Removes backend-authored non-prose markers: audiobook comment blocks and
// image placeholders (images are useless on this e-ink reader).
std::string cleanAppContent(std::string text) {
  size_t pos = 0;
  while ((pos = text.find("{!--", pos)) != std::string::npos) {
    const size_t end = text.find("--}", pos + 4);
    text.erase(pos, end == std::string::npos ? std::string::npos : end - pos + 3);
  }
  pos = 0;
  while ((pos = text.find("[fqimg]", pos)) != std::string::npos) {
    const size_t end = text.find("[/fqimg]", pos + 7);
    text.erase(pos, end == std::string::npos ? std::string::npos : end - pos + 8);
  }
  return text;
}

Error fetchChapter(const Config& cfg, const char* itemId, const char* bookId, std::string& title, std::string& text) {
  if (cfg.mode == Mode::Direct) return direct::chapter(itemId, title, text);
  std::string path = "/api/v1/chapters/";
  path += itemId;
  if (cfg.mode == Mode::Collection) {
    path += "?book_id=";
    path += bookId;
  } else {
    path += "/novel";
  }
  std::string body;
  const Error err = request(cfg, path.c_str(), nullptr, body);
  if (err != Error::Ok) return err;

  PairScanner scan(body);
  std::string best;
  title.clear();
  if (cfg.mode == Mode::Fqweb) {
    // FQWeb returns data.content already stripped to plain text (PUA decoded,
    // tags removed) plus a separate title field.
    while (scan.next()) {
      if (!scan.valueIsString() || scan.value().empty()) continue;
      if (title.empty() && scan.key() == "title") title = scan.value();
      if (scan.key() == "content" && scan.value().size() > best.size()) best = scan.value();
    }
  } else {
    // Loose extraction: the longest string value containing "<p" is the
    // chapter body; the first non-empty "title" value is the chapter title.
    while (scan.next()) {
      if (!scan.valueIsString() || scan.value().empty()) continue;
      if (title.empty() && scan.key() == "title") title = scan.value();
      if (scan.value().size() > best.size() && scan.value().find("<p") != std::string::npos) best = scan.value();
    }
  }
  if (best.empty()) return Error::Protocol;
  text = cfg.mode == Mode::Fqweb ? cleanAppContent(stripHtml(best)) : stripHtml(best);
  if (title.empty()) title = itemId;
  return Error::Ok;
}

}  // namespace fanqie
