#pragma once

// Shared loose-JSON scanning and text helpers for both fanqie clients
// (FanqieApi = self-hosted proxy, FanqieDirect = fanqienovel.com direct).
//
// Parsing is deliberately loose: upstream Tomato payloads shift nesting over
// time, so we scan key/value pairs by name instead of pinning JSON paths.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace fanqie {

inline void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

inline uint32_t hex4(const char* p) {
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) {
    const char c = p[i];
    v <<= 4;
    if (c >= '0' && c <= '9')
      v |= c - '0';
    else if (c >= 'a' && c <= 'f')
      v |= c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
      v |= c - 'A' + 10;
  }
  return v;
}

// Reads a JSON string starting at body[i] (on the opening quote). Returns the
// decoded value and the index just past the closing quote.
inline bool readJsonString(const std::string& body, size_t i, std::string& out, size_t& next) {
  if (i >= body.size() || body[i] != '"') return false;
  ++i;
  out.clear();
  while (i < body.size()) {
    const char c = body[i];
    if (c == '"') {
      next = i + 1;
      return true;
    }
    if (c == '\\') {
      ++i;
      if (i >= body.size()) break;
      const char e = body[i];
      switch (e) {
        case '"':
          out += '"';
          break;
        case '\\':
          out += '\\';
          break;
        case '/':
          out += '/';
          break;
        case 'b':
          out += '\b';
          break;
        case 'f':
          out += '\f';
          break;
        case 'n':
          out += '\n';
          break;
        case 'r':
          out += '\r';
          break;
        case 't':
          out += '\t';
          break;
        case 'u': {
          if (i + 4 < body.size()) {
            uint32_t cp = hex4(body.c_str() + i + 1);
            i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < body.size() && body[i + 1] == '\\' && body[i + 2] == 'u') {
              const uint32_t lo = hex4(body.c_str() + i + 3);
              if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 6;
              }
            }
            appendUtf8(out, cp);
          }
          break;
        }
        default:
          out += e;
          break;
      }
      ++i;
      continue;
    }
    out += c;
    ++i;
  }
  return false;  // unterminated
}

inline size_t skipSpaces(const std::string& body, size_t i) {
  while (i < body.size() && (body[i] == ' ' || body[i] == '\t' || body[i] == '\r' || body[i] == '\n')) ++i;
  return i;
}

// Walks the body emitting "key": "string value" / "key": 123 pairs in order.
class PairScanner {
 public:
  explicit PairScanner(const std::string& body) : body_(body) {}

  bool next() {
    while (i_ < body_.size()) {
      if (body_[i_] != '"') {
        ++i_;
        continue;
      }
      std::string token;
      size_t nxt = 0;
      if (!readJsonString(body_, i_, token, nxt)) return false;
      const size_t after = skipSpaces(body_, nxt);
      if (after < body_.size() && body_[after] == ':') {
        // This string was a key; read its value.
        const size_t vstart = skipSpaces(body_, after + 1);
        std::string value;
        bool isString = false;
        if (vstart < body_.size() && body_[vstart] == '"') {
          if (!readJsonString(body_, vstart, value, nxt)) return false;
          isString = true;
        } else {
          size_t j = vstart;
          while (j < body_.size() && strchr("{}[], \t\r\n", body_[j]) == nullptr) ++j;
          if (j == vstart) {
            i_ = after + 1;  // null / structural; skip this pair
            continue;
          }
          value = body_.substr(vstart, j - vstart);
          nxt = j;
        }
        key_ = token;
        value_ = value;
        isString_ = isString;
        i_ = nxt;
        return true;
      }
      i_ = nxt;  // string inside an array or a stray token; skip
    }
    return false;
  }

  const std::string& key() const { return key_; }
  const std::string& value() const { return value_; }
  bool valueIsString() const { return isString_; }

 private:
  const std::string& body_;
  size_t i_ = 0;
  std::string key_;
  std::string value_;
  bool isString_ = false;
};

// HTML -> plain text: drops tags (</p> becomes '\n'), resolves the common
// entities. PUA code points pass through untouched (decode with the font maps
// afterwards, see FanqiePuaMaps.h).
inline std::string stripHtml(const std::string& html) {
  std::string out;
  out.reserve(html.size());
  bool inTag = false;
  for (size_t i = 0; i < html.size(); ++i) {
    const char c = html[i];
    if (inTag) {
      if (c == '>') inTag = false;
      continue;
    }
    if (c == '<') {
      if (i + 4 <= html.size() && html.compare(i, 4, "</p>") == 0) {
        while (!out.empty() && out.back() == ' ') out.pop_back();
        out += '\n';
      }
      inTag = true;
      continue;
    }
    if (c == '&') {
      const size_t semi = html.find(';', i);
      if (semi != std::string::npos && semi - i <= 10) {
        const std::string ent = html.substr(i + 1, semi - i - 1);
        if (ent == "nbsp")
          out += ' ';
        else if (ent == "amp")
          out += '&';
        else if (ent == "lt")
          out += '<';
        else if (ent == "gt")
          out += '>';
        else if (ent == "quot")
          out += '"';
        else if (ent == "apos")
          out += '\'';
        else if (ent == "ldquo" || ent == "rdquo")
          out += '"';
        else if (ent == "lsquo" || ent == "rsquo")
          out += '\'';
        else if (!ent.empty() && ent[0] == '#') {
          const unsigned long cp = strtoul(ent.c_str() + (ent[1] == 'x' || ent[1] == 'X' ? 2 : 1), nullptr,
                                           (ent[1] == 'x' || ent[1] == 'X') ? 16 : 10);
          appendUtf8(out, cp);
        }
        i = semi;
        continue;
      }
    }
    out += c;
  }
  return out;
}

// Streaming key/value scanner over a chunk-fed body. For huge payloads that
// must not be buffered whole: consumed prefixes are trimmed away, and the
// HTTP transfer can be aborted once enough records have been extracted.
class StreamingPairs {
 public:
  // Feeds a chunk; returns false when the caller should abort the transfer.
  bool feed(const char* data, size_t len) {
    buf_.append(data, len);
    trim();
    return buf_.size() < kBufferLimit;
  }

  // Marks the body complete so a trailing partial value is emitted as-is.
  void finish() { final_ = true; }

  // Extracts the next "key": value pair; false when more data is needed.
  bool next() {
    while (pos_ < buf_.size()) {
      if (buf_[pos_] != '"') {
        ++pos_;
        continue;
      }
      std::string token;
      size_t nxt = 0;
      if (!readJsonString(buf_, pos_, token, nxt)) return false;  // need more
      const size_t after = skipSpaces(buf_, nxt);
      if (after >= buf_.size()) return false;  // need more
      if (buf_[after] != ':') {
        pos_ = nxt;  // array element / stray string; skip
        continue;
      }
      const size_t vstart = skipSpaces(buf_, after + 1);
      if (vstart >= buf_.size()) return false;  // need more
      std::string value;
      bool isString = false;
      if (buf_[vstart] == '"') {
        if (!readJsonString(buf_, vstart, value, nxt)) return false;  // need more
        isString = true;
      } else {
        size_t j = vstart;
        while (j < buf_.size() && strchr("{}[], \t\r\n", buf_[j]) == nullptr) ++j;
        if (j >= buf_.size()) {
          if (!final_) return false;  // number/bool may continue in next chunk
        }
        if (j == vstart) {
          pos_ = after + 1;  // null / structural
          continue;
        }
        value = buf_.substr(vstart, j - vstart);
        nxt = j;
      }
      key_ = token;
      value_ = value;
      isString_ = isString;
      pos_ = nxt;
      return true;
    }
    return false;
  }

  const std::string& key() const { return key_; }
  const std::string& value() const { return value_; }
  bool valueIsString() const { return isString_; }

 private:
  static constexpr size_t kBufferLimit = 96 * 1024;

  void trim() {
    if (pos_ > 32 * 1024) {
      buf_.erase(0, pos_);
      pos_ = 0;
    }
  }

  std::string buf_;
  size_t pos_ = 0;
  std::string key_;
  std::string value_;
  bool isString_ = false;
  bool final_ = false;
};

}  // namespace fanqie
