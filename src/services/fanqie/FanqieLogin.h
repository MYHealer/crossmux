#pragma once

#include "FanqieApi.h"  // Error

#include <map>
#include <string>

// QR-code login against fanqienovel.com (ByteDance passport), ported from the
// verified flow in InkiChang/fanqie-KOReader qrlogin.lua:
//
//   1. GET https://fanqienovel.com/            - warm up cookies
//      (passport_csrf_token), CSRF header value comes from that cookie.
//   2. GET /passport/web/get_qrcode/?...       - returns token +
//      qrcode_index_url (the device renders that URL as a QR code; the user
//      scans it with the Tomato app). The QR lives ~60 s, then the caller
//      re-runs beginLogin().
//   3. Poll /passport/web/check_qrconnect/?... every ~2 s with auto-redirect
//      DISABLED - after the user confirms, the 302 carries Set-Cookie
//      sessionid (or the JSON carries a redirect_url whose chain delivers it).
//
// The full cookie jar survives in /.crosspoint/fanqie/cookie.txt ("k=v" per
// line) and is sent wholesale as the Cookie header for authenticated calls
// (bookshelf sync).
namespace fanqie {
namespace login {

struct QrState {
  std::string token;
  std::string qrcodeUrl;  // encode as QR on screen
  std::string csrf;       // passport_csrf_token value
  std::map<std::string, std::string> jar;
};

// Fetches a fresh QR code (also used to refresh an expired one).
Error beginLogin(QrState& st);

enum class PollResult : uint8_t {
  Waiting,   // status "new": nobody scanned yet
  Scanned,   // scanned / confirming: user action on the phone
  Expired,   // caller must beginLogin() again
  Done,      // session cookie obtained and persisted
};

// One poll round (network call). Call every ~2 s until Done / Expired.
Error pollLogin(QrState& st, PollResult& result);

// True when cookie.txt holds a sessionid.
bool hasSession();
// "k=v; k=v" line for the Cookie header of authenticated requests; empty when
// not logged in.
std::string sessionCookie();
void clearSession();

}  // namespace login
}  // namespace fanqie
