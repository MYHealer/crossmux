#pragma once

// a_bogus web signature for fanqienovel.com (ByteDance passport SDK family).
//
// Ported from yanygm/FQWeb abogus.py (itself ported from
// amxsa/douyin_abogus_python): SM3 double-hash + RC4 + a custom base64 with
// byte-dance alphabet variants. All code points are <= 0xFF so the whole
// pipeline is byte-oriented.
//
// Usage:
//   fanqie::Abogus ab(kChromeUa);
//   std::string qs = "itemId=7173216089122439711";          // urlencoded
//   std::string sig = ab.generateABogus(qs);                 // a_bogus value
//   url = ".../api/reader/full?" + qs + "&a_bogus=" + urlencode(sig);
//
// IMPORTANT: the User-Agent passed to the constructor must be byte-identical
// to the User-Agent header actually sent with the request.

#include <cstdint>
#include <string>

namespace fanqie {

class Abogus {
 public:
  explicit Abogus(const char* userAgent);

  // Generates the a_bogus parameter for the given urlencoded query string
  // (the string WITHOUT a_bogus itself). Caller percent-encodes the returned
  // value the same way it encodes any query value before appending it.
  std::string generateABogus(const std::string& urlParams);

#ifdef ABOGUS_TEST
  // Deterministic test vector: fixes every entropy source.
  // r1..r3 replace random()*10000 integer part (0..9999) for list_1/2/3,
  // endDelta replaces randint(4,8), screenY the coin flip (0/30),
  // startMs replaces the wall clock.
  void setTestVector(uint64_t startMs, uint32_t r1, uint32_t r2, uint32_t r3,
                     uint32_t endDelta, uint32_t screenY);

  // Runs generateABogus while printing every intermediate value (hex) to
  // stdout, matching the Python reference dump format for diffing.
  std::string debugDump(const std::string& urlParams);
#endif

 private:
  void initUaCode();
  std::string generateResult(const std::string& s, const char* alphabet) const;
  static std::string rc4(const std::string& data, const std::string& key);
  static std::string sm3(const uint8_t* data, size_t len);

  std::string ua_;
  uint8_t uaCode_[32] = {};
  std::string browser_;   // "w|h|..." browser info string
  uint32_t browserLen_ = 0;
#ifdef ABOGUS_TEST
  bool testMode_ = false;
  bool verbose_ = false;
  uint64_t testStartMs_ = 0;
  uint32_t testR_[3] = {};
  uint32_t testEndDelta_ = 6;
  uint32_t testScreenY_ = 0;
#endif
};

}  // namespace fanqie
