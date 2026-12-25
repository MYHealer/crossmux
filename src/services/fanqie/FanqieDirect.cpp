#include "FanqieDirect.h"

#include <Logging.h>
#include <WeReadHttpClient.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "Abogus.h"
#include "FanqiePuaMaps.h"
#include "FanqieText.h"

namespace fanqie {
namespace direct {
namespace {

constexpr const char* kHost = "https://fanqienovel.com";
// Must stay byte-identical to the User-Agent handed to Abogus: a_bogus signs
// the UA bytes.
constexpr const char* kUa =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0 Safari/537.36";
constexpr size_t kMaxBodyBytes = 256 * 1024;
constexpr int kTimeoutMs = 20000;
constexpr size_t kMaxChapters = 800;  // heap guard, matches the proxy client
constexpr size_t kMaxSearchHits = 20;

std::string urlencode(const std::string& s) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 3);
  for (const unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
        c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 15];
    }
  }
  return out;
}

Error httpGet(const char* url, const char* referer, bool isMobile, std::string& body) {
  if (WiFi.status() != WL_CONNECTED) return Error::NoWifi;
  LOG_INF("FANQIE", "direct GET %s", url);

  const WeReadHttpClient::Header headers[] = {
      {"User-Agent", kUa},
      {"Referer", referer},
      {"ismobile", "0"},
  };
  WeReadHttpClient::RequestOptions opts;
  opts.headers = headers;
  opts.headerCount = isMobile ? 3 : 2;
  opts.timeoutMs = kTimeoutMs;
  int status = 0;
  const WeReadHttpClient::Result result = WeReadHttpClient::request(
      url, opts,
      [&body](const uint8_t* data, size_t len) {
        if (body.size() + len > kMaxBodyBytes) return false;
        body.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      [](const char*, const char*) {}, status);
  if (result != WeReadHttpClient::Result::Ok) return Error::Network;
  if (status < 200 || status >= 300) {
    LOG_INF("FANQIE", "direct HTTP status %d", status);
    return Error::Http;
  }
  return Error::Ok;
}

// Removes the search-highlight tags the API wraps matched words in.
std::string stripEm(std::string s) {
  size_t p;
  while ((p = s.find("<em>")) != std::string::npos) s.erase(p, 4);
  while ((p = s.find("</em>")) != std::string::npos) s.erase(p, 5);
  return s;
}

void setField(char* dst, size_t cap, const std::string& value) {
  snprintf(dst, cap, "%.*s", static_cast<int>(cap - 1), value.c_str());
}

}  // namespace

Error search(const char* query, std::vector<ShelfBook>& out) {
  static Abogus ab(kUa);
  std::string params = "filter=127,127,127,127&page_count=20&page_index=0&query_type=0&query_word=";
  params += urlencode(query);
  const std::string sig = ab.generateABogus(params);

  std::string url = kHost;
  url += "/api/author/search/search_book/v1?";
  url += params;
  url += "&a_bogus=";
  url += urlencode(sig);

  std::string body;
  const Error err = httpGet(url.c_str(), "https://fanqienovel.com/", false, body);
  if (err != Error::Ok) return err;
  if (body.empty()) return Error::Protocol;

  PairScanner scan(body);
  ShelfBook cur{};
  while (scan.next()) {
    const std::string& key = scan.key();
    const std::string& value = scan.value();
    if (key == "book_id" && !value.empty()) {
      if (cur.bookId[0] != '\0' && cur.title[0] != '\0') out.push_back(cur);
      cur = ShelfBook{};
      setField(cur.bookId, sizeof(cur.bookId), value);
    } else if (cur.bookId[0] != '\0') {
      if (key == "book_name" && scan.valueIsString() && !value.empty() && cur.title[0] == '\0') {
        std::string t = stripEm(value);
        decodePua(t, false);  // search results use the search font
        setField(cur.title, sizeof(cur.title), t);
      } else if (key == "author" && scan.valueIsString() && !value.empty() && cur.author[0] == '\0') {
        std::string a = value;
        decodePua(a, false);
        setField(cur.author, sizeof(cur.author), a);
      }
    }
    if (out.size() >= kMaxSearchHits) break;
  }
  if (cur.bookId[0] != '\0' && cur.title[0] != '\0') out.push_back(cur);
  return out.empty() ? Error::Protocol : Error::Ok;
}

Error directory(const char* bookId, std::vector<TocItem>& out) {
  if (WiFi.status() != WL_CONNECTED) return Error::NoWifi;

  const std::string referer = std::string("https://fanqienovel.com/page/") + bookId;
  char query[96];
  snprintf(query, sizeof(query), "/api/reader/directory/detail?bookId=%s&page_num=1&page_count=500", bookId);
  std::string url = kHost;
  url += query;
  LOG_INF("FANQIE", "direct GET %s (streaming)", url.c_str());

  // The upstream ignores page_num/page_count and returns the whole list in
  // one ~400 KB body, so parse on the fly and abort past the chapter cap.
  StreamingPairs scan;
  TocItem cur{};
  bool aborted = false;
  int status = 0;

  const WeReadHttpClient::Header headers[] = {
      {"User-Agent", kUa},
      {"Referer", referer.c_str()},
  };
  WeReadHttpClient::RequestOptions opts;
  opts.headers = headers;
  opts.headerCount = 2;
  opts.timeoutMs = kTimeoutMs;
  const WeReadHttpClient::Result result = WeReadHttpClient::request(
      url.c_str(), opts,
      [&scan, &cur, &out, &aborted](const uint8_t* data, size_t len) {
        if (!scan.feed(reinterpret_cast<const char*>(data), len)) {
          aborted = true;
          return false;
        }
        while (scan.next()) {
          const std::string& key = scan.key();
          const std::string& value = scan.value();
          if ((key == "item_id" || key == "itemId") && !value.empty()) {
            if (cur.itemId[0] != '\0') out.push_back(cur);
            cur = TocItem{};
            snprintf(cur.itemId, sizeof(cur.itemId), "%.*s", static_cast<int>(sizeof(cur.itemId) - 1), value.c_str());
          } else if (cur.itemId[0] != '\0' && (key == "title" || key == "chapter_title") && scan.valueIsString() &&
                     !value.empty() && cur.title[0] == '\0') {
            std::string t = value;
            decodePua(t, true);  // directory titles use the content font
            snprintf(cur.title, sizeof(cur.title), "%.*s", static_cast<int>(sizeof(cur.title) - 1), t.c_str());
          }
          if (out.size() >= kMaxChapters) {
            aborted = true;
            return false;
          }
        }
        return true;
      },
      [](const char*, const char*) {}, status);

  if (out.empty() && !aborted && result != WeReadHttpClient::Result::Ok) return Error::Network;
  if (out.empty() && !aborted && status >= 300) return Error::Http;

  // Flush the pending record only when it is complete: on cap/limit abort the
  // scanner sits between itemId and title, and a title-less entry is useless.
  if (cur.itemId[0] != '\0' && cur.title[0] != '\0' && out.size() < kMaxChapters) {
    out.push_back(cur);
  }
  scan.finish();
  return out.empty() ? Error::Protocol : Error::Ok;
}

Error chapter(const char* itemId, std::string& title, std::string& text) {
  static Abogus ab(kUa);
  const std::string params = std::string("itemId=") + itemId;
  const std::string sig = ab.generateABogus(params);

  std::string url = kHost;
  url += "/api/reader/full?";
  url += params;
  url += "&a_bogus=";
  url += urlencode(sig);

  std::string body;
  const Error err = httpGet(url.c_str(), "https://fanqienovel.com/", true, body);
  if (err != Error::Ok) return err;
  if (body.empty()) return Error::Protocol;

  PairScanner scan(body);
  std::string best;
  title.clear();
  while (scan.next()) {
    if (!scan.valueIsString() || scan.value().empty()) continue;
    if (title.empty() && (scan.key() == "chapterTitle" || scan.key() == "title")) {
      title = scan.value();
    }
    if (scan.key() == "content" && scan.value().size() > best.size()) best = scan.value();
  }
  if (best.empty()) return Error::Protocol;

  text = stripHtml(best);
  decodePua(text, true);
  if (!title.empty()) decodePua(title, true);
  if (title.empty()) title = itemId;
  return Error::Ok;
}

// ---------------------------------------------------------------------------
// Bookshelf sync (requires a logged-in session cookie).
namespace {

// GET/POST with arbitrary extra headers (Cookie etc.).
Error requestFull(const char* url, const char* method, const char* jsonBody, const WeReadHttpClient::Header* headers,
                  size_t headerCount, std::string& body) {
  if (WiFi.status() != WL_CONNECTED) return Error::NoWifi;
  LOG_INF("FANQIE", "direct %s %s", method, url);
  WeReadHttpClient::RequestOptions opts;
  opts.method = method;
  opts.headers = headers;
  opts.headerCount = headerCount;
  opts.timeoutMs = kTimeoutMs;
  if (jsonBody != nullptr) {
    opts.body = reinterpret_cast<const uint8_t*>(jsonBody);
    opts.bodySize = strlen(jsonBody);
  }
  int status = 0;
  const WeReadHttpClient::Result result = WeReadHttpClient::request(
      url, opts,
      [&body](const uint8_t* data, size_t len) {
        if (body.size() + len > kMaxBodyBytes) return false;
        body.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      [](const char*, const char*) {}, status);
  if (result != WeReadHttpClient::Result::Ok) return Error::Network;
  if (status < 200 || status >= 300) {
    LOG_INF("FANQIE", "direct HTTP status %d", status);
    return Error::Http;
  }
  return Error::Ok;
}

struct ShelfEntry {
  std::string bookId;
  std::string itemId = "0";  // last-read chapter id, needed by multidetail
};

}  // namespace

Error shelf(const std::string& cookie, std::vector<ShelfBook>& out) {
  if (WiFi.status() != WL_CONNECTED) return Error::NoWifi;

  // 1) Shelf ids in reading order.
  const WeReadHttpClient::Header getHeaders[] = {
      {"User-Agent", kUa},
      {"Cookie", cookie.c_str()},
  };
  std::string body;
  const Error err = requestFull(
      "https://fanqienovel.com/reading/bookapi/bookshelf/info/v:version/"
      "?aid=1967&iid=0&version_code=57700&update_version_code=57700",
      "GET", nullptr, getHeaders, 2, body);
  if (err != Error::Ok) return err;
  if (body.empty()) return Error::Protocol;

  // Entries carry book_id plus the last-read item_id; field order inside each
  // entry is not guaranteed, so both orderings are handled.
  std::vector<ShelfEntry> shelf;
  ShelfEntry cur;
  std::string orphanItemId;
  bool inEntry = false;
  PairScanner scan(body);
  while (scan.next()) {
    const std::string& key = scan.key();
    const std::string& value = scan.value();
    if (key == "book_id" && !value.empty()) {
      if (inEntry && !cur.bookId.empty()) shelf.push_back(cur);
      cur = ShelfEntry{};
      cur.itemId = orphanItemId.empty() ? "0" : orphanItemId;
      orphanItemId.clear();
      cur.bookId = value;
      inEntry = true;
    } else if (key == "item_id" && !value.empty() && inEntry) {
      if (cur.bookId.empty()) {
        orphanItemId = value;  // item_id arrived before its book_id
      } else if (cur.itemId == "0") {
        cur.itemId = value;
      }
    }
    if (shelf.size() >= kMaxChapters) break;
  }
  if (inEntry && !cur.bookId.empty()) shelf.push_back(cur);
  if (shelf.empty()) return Error::Ok;  // empty shelf is a valid state

  // 2) Batch-detail the ids for titles/authors.
  std::string req = "{\"books\":[";
  for (size_t i = 0; i < shelf.size(); ++i) {
    if (i > 0) req += ',';
    req += "{\"book_id\":\"";
    req += shelf[i].bookId;
    req += "\",\"item_id\":\"";
    req += shelf[i].itemId;
    req += "\"}";
  }
  req += "]}";
  body.clear();
  const Error err2 =
      requestFull("https://fanqienovel.com/api/bookshelf/multidetail", "POST", req.c_str(), getHeaders, 2, body);
  // Titles collected from the batch call; entries stay in shelf order.
  std::vector<ShelfBook> details(shelf.size());
  for (size_t i = 0; i < shelf.size(); ++i) {
    snprintf(details[i].bookId, sizeof(details[i].bookId), "%s", shelf[i].bookId.c_str());
  }
  if (err2 == Error::Ok && !body.empty()) {
    size_t idx = 0;
    PairScanner dscan(body);
    while (dscan.next()) {
      const std::string& key = dscan.key();
      const std::string& value = dscan.value();
      if (key == "book_id" && !value.empty()) {
        const auto it = std::find_if(shelf.begin(), shelf.end(),
                                     [&value](const ShelfEntry& e) { return e.bookId == value; });
        if (it != shelf.end()) idx = static_cast<size_t>(it - shelf.begin());
      } else if (key == "book_name" && dscan.valueIsString() && !value.empty()) {
        std::string t = stripEm(value);
        decodePua(t, true);
        snprintf(details[idx].title, sizeof(details[idx].title), "%.*s",
                 static_cast<int>(sizeof(details[idx].title) - 1), t.c_str());
      } else if (key == "author" && dscan.valueIsString() && !value.empty()) {
        std::string a = value;
        decodePua(a, true);
        snprintf(details[idx].author, sizeof(details[idx].author), "%.*s",
                 static_cast<int>(sizeof(details[idx].author) - 1), a.c_str());
      }
    }
  }

  // 3) Fallback: per-book public detail for unnamed entries.
  for (size_t i = 0; i < shelf.size() && i < 50; ++i) {
    if (details[i].title[0] != '\0') continue;
    const std::string url = std::string("https://fanqienovel.com/api/book/info?bookId=") + shelf[i].bookId;
    const std::string referer = std::string("https://fanqienovel.com/page/") + shelf[i].bookId;
    const WeReadHttpClient::Header detailHeaders[] = {
        {"User-Agent", kUa},
        {"Referer", referer.c_str()},
    };
    std::string dbody;
    if (requestFull(url.c_str(), "GET", nullptr, detailHeaders, 2, dbody) != Error::Ok) continue;
    std::string title, author;
    PairScanner ascan(dbody);
    while (ascan.next()) {
      if (ascan.key() == "bookName" && ascan.valueIsString() && title.empty())
        title = ascan.value();
      else if (ascan.key() == "author" && ascan.valueIsString() && author.empty())
        author = ascan.value();
    }
    decodePua(title, true);
    decodePua(author, true);
    if (!title.empty()) {
      snprintf(details[i].title, sizeof(details[i].title), "%.*s", static_cast<int>(sizeof(details[i].title) - 1),
               title.c_str());
    }
    if (!author.empty()) {
      snprintf(details[i].author, sizeof(details[i].author), "%.*s", static_cast<int>(sizeof(details[i].author) - 1),
               author.c_str());
    }
  }

  std::copy_if(std::make_move_iterator(details.begin()), std::make_move_iterator(details.end()),
               std::back_inserter(out), [](const ShelfBook& b) {
                 return b.bookId[0] != '\0' && b.title[0] != '\0';
               });
  return out.empty() ? Error::Protocol : Error::Ok;
}

}  // namespace direct
}  // namespace fanqie
