#pragma once

#include <string>
#include <vector>

#include "../FanqieApi.h"  // Error, ShelfBook, TocItem

// Direct fanqienovel.com web client - no self-hosted proxy needed.
//
// All requests are bare GETs with a desktop Chrome User-Agent + Referer; the
// two signed endpoints (search, chapter content) carry an a_bogus signature
// generated on-device by fanqie::Abogus (SM3 + RC4, see fanqie/Abogus.h).
// Verified against the live site with a clean, cookie-less client.
//
// Notes:
//  - Book titles from search use a separate obfuscation font (SEARCH_MAP) from
//    chapter text / directory titles (FONT_MAP); decoding happens here.
//  - The directory endpoint ignores its paging parameters and always returns
//    the full chapter list (hundreds of KB), so it is parsed streaming.
namespace fanqie {
namespace direct {

// Keyword search. `out` receives up to ~20 hits.
Error search(const char* query, std::vector<ShelfBook>& out);

// Full chapter list, parsed streaming. Capped at 800 items (heap guard,
// matches the proxy client).
Error directory(const char* bookId, std::vector<TocItem>& out);

// Chapter content. Free chapters return the full text; locked chapters return
// the short trial fragment the API serves for them.
Error chapter(const char* itemId, std::string& title, std::string& text);

// Logged-in bookshelf sync: /reading/bookapi/bookshelf/info (book ids in
// shelf order) followed by /api/bookshelf/multidetail for the titles, with a
// per-book detail fallback for entries the batch call left unnamed.
// `cookie` is the full Cookie header value from login::sessionCookie().
Error shelf(const std::string& cookie, std::vector<ShelfBook>& out);

}  // namespace direct
}  // namespace fanqie
