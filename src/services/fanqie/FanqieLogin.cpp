#include "FanqieLogin.h"

#include <HalStorage.h>
#include <Logging.h>
#include <WeReadHttpClient.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>

#include "FanqieText.h"

namespace fanqie {
namespace login {
namespace {

constexpr const char* kCookiePath = "/.crosspoint/fanqie/cookie.txt";
constexpr const char* kLoginPage = "https://fanqienovel.com/";
constexpr const char* kHost = "https://fanqienovel.com";
constexpr int kTimeoutMs = 15000;
constexpr size_t kMaxBodyBytes = 64 * 1024;
constexpr int kMaxRedirectHops = 5;

// Must stay byte-identical to the UA used elsewhere for fanqienovel.com.
constexpr const char* kUa =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0 Safari/537.36";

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

bool ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b))) return false;
    ++a;
    ++b;
  }
  return *a == *b;
}

// Merges one "k=v; Path=/; ..." Set-Cookie value into the jar.
void mergeSetCookie(std::map<std::string, std::string>& jar, const std::string& raw) {
  const size_t eq = raw.find('=');
  const size_t semi = raw.find(';');
  if (eq == std::string::npos || eq == 0) return;
  const size_t valueEnd = semi == std::string::npos ? raw.size() : semi;
  std::string name = raw.substr(0, eq);
  std::string value = raw.substr(eq + 1, valueEnd - eq - 1);
  while (!name.empty() && (name.back() == ' ')) name.pop_back();
  if (name.empty()) return;
  jar[name] = value;
}

std::string cookieHeader(const std::map<std::string, std::string>& jar) {
  std::string out;
  for (const auto& kv : jar) {
    if (!out.empty()) out += "; ";
    out += kv.first;
    out += '=';
    out += kv.second;
  }
  return out;
}

// Simple cookie persistence: one "name=value" per line.
void persistJar(const std::map<std::string, std::string>& jar) {
  std::string content;
  for (const auto& kv : jar) {
    content += kv.first;
    content += '=';
    content += kv.second;
    content += '\n';
  }
  Storage.ensureDirectoryExists("/.crosspoint/fanqie");
  Storage.writeFile(kCookiePath, String(content.c_str()));
}

std::map<std::string, std::string> loadJar() {
  std::map<std::string, std::string> jar;
  const String content = Storage.readFile(kCookiePath);
  if (content.length() == 0) return jar;
  std::string line;
  const std::string all(content.c_str());
  for (const char c : all) {
    if (c == '\n' || c == '\r') {
      const size_t eq = line.find('=');
      if (eq != std::string::npos && eq > 0) jar[line.substr(0, eq)] = line.substr(eq + 1);
      line.clear();
      continue;
    }
    line += c;
  }
  const size_t eq = line.find('=');
  if (eq != std::string::npos && eq > 0) jar[line.substr(0, eq)] = line.substr(eq + 1);
  return jar;
}

// Response collection: body + all Set-Cookie + Location.
struct Response {
  std::string body;
  std::vector<std::pair<std::string, std::string>> setCookies;
  std::string location;
  int status = 0;
  bool networkError = false;
};

// GET with the given cookies, redirects disabled (30x is surfaced as-is).
Response get(const char* url, const std::map<std::string, std::string>& jar, const char* csrf) {
  Response r;
  std::string cookie = cookieHeader(jar);
  const WeReadHttpClient::Header headers[] = {
      {"User-Agent", kUa},
      {"Cookie", cookie.c_str()},
      {"x-tt-passport-csrf-token", csrf != nullptr ? csrf : ""},
  };
  WeReadHttpClient::RequestOptions opts;
  opts.headers = headers;
  opts.headerCount = csrf != nullptr ? 3 : 2;
  opts.timeoutMs = kTimeoutMs;
  opts.disableAutoRedirect = true;
  const WeReadHttpClient::Result result = WeReadHttpClient::request(
      url, opts,
      [&r](const uint8_t* data, size_t len) {
        if (r.body.size() + len > kMaxBodyBytes) return false;
        r.body.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      [&r](const char* name, const char* value) {
        if (ieq(name, "set-cookie"))
          r.setCookies.emplace_back(name, value);
        else if (ieq(name, "location"))
          r.location = value;
      },
      r.status);
  r.networkError = result != WeReadHttpClient::Result::Ok;
  return r;
}

const std::string* jarValue(const std::map<std::string, std::string>& jar, const char* name) {
  const auto it = jar.find(name);
  return it == jar.end() ? nullptr : &it->second;
}

std::string commonParams(const char* extraKey, const char* extraValue) {
  // ByteDance passport SDK common parameters (qrlogin.lua COMMON_PARAMS).
  std::string s =
      "passport_jssdk_version=3.0.16&passport_jssdk_type=normal&aid=2503&language=zh&"
      "account_sdk_source=web";
  if (extraKey != nullptr) {
    s += '&';
    s += extraKey;
    s += '=';
    s += extraValue;
  }
  return s;
}

}  // namespace

Error beginLogin(QrState& st) {
  // Step 1: warm-up visit - the server hands out passport_csrf_token.
  Response warm = get(kLoginPage, st.jar, nullptr);
  for (const auto& sc : warm.setCookies) mergeSetCookie(st.jar, sc.second);
  if (warm.networkError) return Error::Network;
  const std::string* csrf = jarValue(st.jar, "passport_csrf_token");
  st.csrf = csrf != nullptr ? *csrf : "";

  // Step 2: request the QR code.
  std::string url = kHost;
  url += "/passport/web/get_qrcode/?";
  url += commonParams("need_logo", "true");
  url += "&next=";
  url += urlencode(kLoginPage);

  Response resp = get(url.c_str(), st.jar, st.csrf.c_str());
  for (const auto& sc : resp.setCookies) mergeSetCookie(st.jar, sc.second);
  const std::string* refreshed = jarValue(st.jar, "passport_csrf_token");
  if (refreshed != nullptr) st.csrf = *refreshed;
  if (resp.networkError) return Error::Network;
  if (resp.status < 200 || resp.status >= 300) return Error::Http;

  PairScanner scan(resp.body);
  st.token.clear();
  st.qrcodeUrl.clear();
  while (scan.next()) {
    if (scan.key() == "token" && scan.valueIsString())
      st.token = scan.value();
    else if (scan.key() == "qrcode_index_url" && scan.valueIsString())
      st.qrcodeUrl = scan.value();
  }
  if (st.token.empty() || st.qrcodeUrl.empty()) return Error::Protocol;
  return Error::Ok;
}

namespace {

// Follows a redirect chain manually (30x Location hops), merging cookies,
// until the jar gains a sessionid or the chain ends.
Error followRedirectsForSession(QrState& st, std::string url) {
  for (int hop = 0; hop < kMaxRedirectHops; ++hop) {
    Response r = get(url.c_str(), st.jar, st.csrf.c_str());
    for (const auto& sc : r.setCookies) mergeSetCookie(st.jar, sc.second);
    if (jarValue(st.jar, "sessionid") != nullptr) {
      persistJar(st.jar);
      return Error::Ok;
    }
    if (r.networkError) return Error::Network;
    if (r.location.empty()) break;
    url = r.location;
  }
  return Error::Protocol;
}

}  // namespace

Error pollLogin(QrState& st, PollResult& result) {
  result = PollResult::Waiting;
  std::string url = kHost;
  url += "/passport/web/check_qrconnect/?";
  url += commonParams("token", st.token.c_str());
  url += "&next=/";

  Response resp = get(url.c_str(), st.jar, st.csrf.c_str());
  for (const auto& sc : resp.setCookies) mergeSetCookie(st.jar, sc.second);
  if (jarValue(st.jar, "sessionid") != nullptr) {
    persistJar(st.jar);
    result = PollResult::Done;
    return Error::Ok;
  }
  if (resp.networkError) return Error::Network;

  std::string status;
  std::string redirectUrl;
  if (!resp.body.empty()) {
    // Loose scan: only this endpoint's known keys are trusted. (The "data"
    // wrapper is an object, which the pair scanner skips entirely, so the
    // nested keys surface flat anyway.)
    PairScanner scan(resp.body);
    while (scan.next()) {
      if (scan.key() == "status" && scan.valueIsString() && status.empty())
        status = scan.value();
      else if (scan.key() == "redirect_url" && scan.valueIsString() && redirectUrl.empty()) {
        redirectUrl = scan.value();
      }
    }
  }
  if (redirectUrl.empty()) redirectUrl = resp.location;

  if (status == "expired") {
    result = PollResult::Expired;
    return Error::Ok;
  }
  if (status == "confirmed" || status == "success") {
    if (redirectUrl.empty()) return Error::Protocol;
    const Error err = followRedirectsForSession(st, redirectUrl);
    if (err == Error::Ok) result = PollResult::Done;
    return err;
  }
  if (status == "scanned" || status == "confirming" || status == "confirm") {
    result = PollResult::Scanned;
  }
  return Error::Ok;  // "new" and anything else: keep waiting
}

bool hasSession() {
  std::map<std::string, std::string> jar = loadJar();
  return jarValue(jar, "sessionid") != nullptr;
}

std::string sessionCookie() {
  const std::map<std::string, std::string> jar = loadJar();
  return cookieHeader(jar);
}

void clearSession() {
  std::map<std::string, std::string> jar = loadJar();
  const auto it = jar.find("sessionid");
  if (it == jar.end()) return;
  jar.erase(it);
  persistJar(jar);
}

}  // namespace login
}  // namespace fanqie
