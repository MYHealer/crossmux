#include "Abogus.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <cstdlib>

namespace fanqie {
namespace {

constexpr char kAlphabetS3[] =
    "ckdp1h4ZKsUB80/Mfvw36XIgR25+WQAlEi7NLboqYTOPuzmFjJnryx9HVGDaStCe";
constexpr char kAlphabetS4[] =
    "Dkdpgh2ZmsQB80/MfvV36XI1R45-WUAlEixNLwoqYTOPuzKFjJnry79HbGcaStCe";
constexpr const char* kEndString = "cus";

// ---------------------------------------------------------------- SM3 ----
constexpr uint32_t kSm3Iv[8] = {0x7380166f, 0x4914b2b9, 0x172442d7, 0xda8a0600,
                                0xa96f30bc, 0x163138aa, 0xe38dee4d, 0xb0fb0e4e};

inline uint32_t rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
inline uint32_t p0(uint32_t x) { return x ^ rotl(x, 9) ^ rotl(x, 17); }
inline uint32_t p1(uint32_t x) { return x ^ rotl(x, 15) ^ rotl(x, 23); }

void sm3Compress(uint32_t v[8], const uint8_t block[64]) {
  uint32_t w[68], wp[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
           (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
  }
  for (int i = 16; i < 68; ++i) {
    w[i] = p1(w[i - 16] ^ w[i - 9] ^ rotl(w[i - 3], 15)) ^ rotl(w[i - 13], 7) ^
           w[i - 6];
  }
  for (int i = 0; i < 64; ++i) wp[i] = w[i] ^ w[i + 4];

  uint32_t a = v[0], b = v[1], c = v[2], d = v[3];
  uint32_t e = v[4], f = v[5], g = v[6], h = v[7];
  for (int j = 0; j < 64; ++j) {
    const uint32_t tj = j < 16 ? 0x79cc4519u : 0x7a879d8au;
    const uint32_t rot = rotl(tj, j % 32);
    const uint32_t ff = j < 16 ? (a ^ b ^ c) : ((a & b) | (a & c) | (b & c));
    const uint32_t gg = j < 16 ? (e ^ f ^ g) : ((e & f) | (~e & g));
    const uint32_t ss1 = rotl(rotl(a, 12) + e + rot, 7);
    const uint32_t ss2 = ss1 ^ rotl(a, 12);
    const uint32_t tt1 = ff + d + ss2 + wp[j];
    const uint32_t tt2 = gg + h + ss1 + w[j];
    d = c;
    c = rotl(b, 9);
    b = a;
    a = tt1;
    h = g;
    g = rotl(f, 19);
    f = e;
    e = p0(tt2);
  }
  v[0] ^= a; v[1] ^= b; v[2] ^= c; v[3] ^= d;
  v[4] ^= e; v[5] ^= f; v[6] ^= g; v[7] ^= h;
}

void sm3Hash(const uint8_t* data, size_t len, uint8_t out[32]) {
  uint32_t v[8];
  for (int i = 0; i < 8; ++i) v[i] = kSm3Iv[i];

  const size_t fullBlocks = len / 64;
  for (size_t i = 0; i < fullBlocks; ++i) sm3Compress(v, data + i * 64);

  // Padding: 0x80, zeros, 64-bit big-endian bit length.
  uint8_t tail[128] = {};
  const size_t rem = len % 64;
  memcpy(tail, data + fullBlocks * 64, rem);
  tail[rem] = 0x80;
  const uint64_t bits = (uint64_t)len * 8;
  const size_t tailLen = rem + 1 <= 56 ? 64 : 128;
  for (int i = 0; i < 8; ++i) {
    tail[tailLen - 1 - i] = uint8_t(bits >> (8 * i));
  }
  sm3Compress(v, tail);
  if (tailLen == 128) sm3Compress(v, tail + 64);

  for (int i = 0; i < 8; ++i) {
    out[i * 4] = uint8_t(v[i] >> 24);
    out[i * 4 + 1] = uint8_t(v[i] >> 16);
    out[i * 4 + 2] = uint8_t(v[i] >> 8);
    out[i * 4 + 3] = uint8_t(v[i]);
  }
}

std::string sm3Bytes(const uint8_t* data, size_t len) {
  uint8_t digest[32];
  sm3Hash(data, len, digest);
  return std::string(reinterpret_cast<const char*>(digest), 32);
}

uint64_t nowMs() {
#ifdef ABOGUS_TEST
  return 0;
#else
  return (uint64_t)time(nullptr) * 1000ull;
#endif
}

uint32_t nextEntropy() {
#ifdef ABOGUS_TEST
  return 0;
#else
  return uint32_t(uint64_t(rand()) * 10000u / uint64_t(RAND_MAX));
#endif
}

std::string hexBytes(const std::string& s) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(s.size() * 2);
  for (unsigned char c : s) {
    out += kHex[c >> 4];
    out += kHex[c & 15];
  }
  return out;
}

}  // namespace

Abogus::Abogus(const char* userAgent) : ua_(userAgent ? userAgent : "") {
  // Fixed browser info: a desktop Chrome window on Win32. The server cannot
  // distinguish fixed values from randomized ones.
  browser_ =
      "1920|1080|1920|1080|0|0|0|0|1920|1080|1920|1080|1920|1080|24|24|Win32";
  browserLen_ = (uint32_t)browser_.size();
  initUaCode();
}

#ifdef ABOGUS_TEST
void Abogus::setTestVector(uint64_t startMs, uint32_t r1, uint32_t r2,
                           uint32_t r3, uint32_t endDelta, uint32_t screenY) {
  testMode_ = true;
  testStartMs_ = startMs;
  testR_[0] = r1;
  testR_[1] = r2;
  testR_[2] = r3;
  testEndDelta_ = endDelta;
  testScreenY_ = screenY;
  char buf[96];
  snprintf(buf, sizeof(buf),
           "1920|1080|1920|1080|0|%u|0|0|1920|1080|1920|1080|1920|1080|24|24|"
           "Win32",
           (unsigned)screenY);
  browser_ = buf;
  browserLen_ = (uint32_t)browser_.size();
}
#endif

std::string Abogus::rc4(const std::string& data, const std::string& key) {
  uint8_t s[256];
  for (int i = 0; i < 256; ++i) s[i] = uint8_t(i);
  // NB: key may contain NUL bytes (UA key is "\x00\x01\x0e"), so the length
  // comes from std::string, never strlen().
  const size_t keyLen = key.size();
  uint8_t j = 0;
  for (int i = 0; i < 256; ++i) {
    j = uint8_t(j + s[i] + uint8_t(key[i % keyLen]));
    const uint8_t t = s[i];
    s[i] = s[j];
    s[j] = t;
  }
  std::string out;
  out.reserve(data.size());
  uint8_t i = 0;
  j = 0;
  for (char ch : data) {
    i = uint8_t(i + 1);
    j = uint8_t(j + s[i]);
    const uint8_t t = s[i];
    s[i] = s[j];
    s[j] = t;
    out += char(s[(s[i] + s[j]) % 256] ^ uint8_t(ch));
  }
  return out;
}

// Custom base64 over the given alphabet, matching abogus.py generate_result.
std::string Abogus::generateResult(const std::string& s, const char* alphabet) const {
  std::string r;
  const size_t n = s.size();
  for (size_t i = 0; i < n; i += 3) {
    uint32_t value;
    if (i + 2 < n) {
      value = (uint32_t(uint8_t(s[i])) << 16) |
              (uint32_t(uint8_t(s[i + 1])) << 8) | uint32_t(uint8_t(s[i + 2]));
    } else if (i + 1 < n) {
      value =
          (uint32_t(uint8_t(s[i])) << 16) | (uint32_t(uint8_t(s[i + 1])) << 8);
    } else {
      value = uint32_t(uint8_t(s[i])) << 16;
    }
    static const uint32_t kMasks[4] = {0xFC0000, 0x03F000, 0x0FC0, 0x3F};
    for (int k = 0; k < 4; ++k) {
      const int j = 18 - 6 * k;
      if (j == 6 && i + 1 >= n) break;
      if (j == 0 && i + 2 >= n) break;
      r += alphabet[(value & kMasks[k]) >> j];
    }
  }
  const size_t pad = (4 - r.size() % 4) % 4;
  r.append(pad, '=');
  return r;
}

void Abogus::initUaCode() {
  // key = "\x00\x01\x0e" (chr(int(x)) of [0.00390625, 1, 14])
  const std::string enc = rc4(ua_, std::string("\x00\x01\x0e", 3));
  const std::string b64 = generateResult(enc, kAlphabetS3);
  const std::string digest =
      sm3Bytes(reinterpret_cast<const uint8_t*>(b64.data()), b64.size());
  memcpy(uaCode_, digest.data(), 32);
}

std::string Abogus::generateABogus(const std::string& urlParams) {
  // --- string_1: three 4-byte random chunks --------------------------------
  // Mirrors random_list: lo = int(r)&255, hi = int(r)>>8; then
  //   s1: lo&170|1, lo&85|2, hi&170|5, hi&85|40
  //   s2: lo&170|1, lo&85|0, hi&170|0, hi&85|0
  //   s3: lo&170|1, lo&85|0, hi&170|5, hi&85|0
  uint32_t rv[3];
  for (int k = 0; k < 3; ++k) {
#ifdef ABOGUS_TEST
    rv[k] = testR_[k];
#else
    rv[k] = nextEntropy();
#endif
  }
  const uint32_t lo[3] = {rv[0] & 255, rv[1] & 255, rv[2] & 255};
  const uint32_t hi[3] = {rv[0] >> 8, rv[1] >> 8, rv[2] >> 8};
  const uint32_t cfg[3][4] = {{1, 2, 5, 40}, {1, 0, 0, 0}, {1, 0, 5, 0}};
  char s1[12];
  int p = 0;
  for (int k = 0; k < 3; ++k) {
    s1[p++] = char((lo[k] & 170) | cfg[k][0]);
    s1[p++] = char((lo[k] & 85) | cfg[k][1]);
    s1[p++] = char((hi[k] & 170) | cfg[k][2]);
    s1[p++] = char((hi[k] & 85) | cfg[k][3]);
  }
  const std::string string1(s1, 12);

  // --- string_2 --------------------------------------------------------------
#ifdef ABOGUS_TEST
  const uint64_t startMs = testStartMs_;
  const uint32_t delta = testEndDelta_;
#else
  const uint64_t startMs = nowMs();
  const uint32_t delta = 4 + nextEntropy() % 5;
#endif
  const uint64_t endMs = startMs + delta;

  auto doubleSm3 = [](const std::string& input) {
    const std::string h1 =
        sm3Bytes(reinterpret_cast<const uint8_t*>(input.data()), input.size());
    return sm3Bytes(reinterpret_cast<const uint8_t*>(h1.data()), 32);
  };
  const std::string paramsArr = doubleSm3(urlParams + kEndString);
  const std::string methodArr = doubleSm3(std::string("GET") + kEndString);
#ifdef ABOGUS_TEST
  if (verbose_) {
    printf("params_dsm3: %s\n", hexBytes(paramsArr).c_str());
    printf("method_dsm3: %s\n", hexBytes(methodArr).c_str());
    printf("string1: %s\n", hexBytes(string1).c_str());
  }
#endif

  // list_4(a,b,c,d,e,f,g,h,i,j,k,m,n,o,p,q,r) literal:
  //  [0]=44  [1]=a  [2..5]=0  [6]=24  [7]=b  [8]=n  [9]=0  [10]=c [11]=d
  //  [12..14]=0 [15]=1 [16]=0 [17]=239 [18]=e [19]=o [20]=f [21]=g
  //  [22..25]=0 [26]=h [27..28]=0 [29]=14 [30]=i [31]=j [32]=0 [33]=k
  //  [34]=m [35]=3 [36]=p [37]=1 [38]=q [39]=1 [40]=r [41..43]=0
  // with a=(end>>24)&255, b=params[21], c=ua[23], d=(end>>16)&255,
  //      e=params[22], f=ua[24], g=(end>>8)&255, h=end&255,
  //      i=(start>>24)&255, j=(start>>16)&255, k=(start>>8)&255, m=start&255,
  //      n=method[21], o=method[22], p=end>>32, q=start>>32, r=browser_len
  uint8_t a[44];
  auto set = [&](int i, uint32_t v) { a[i] = uint8_t(v & 255); };
  set(0, 44);
  set(1, (endMs >> 24) & 255);
  set(6, 24);
  set(7, paramsArr[21]);
  set(8, methodArr[21]);
  set(10, uaCode_[23]);
  set(11, (endMs >> 16) & 255);
  set(15, 1);
  set(17, 239);
  set(18, paramsArr[22]);
  set(19, methodArr[22]);  // o
  set(20, uaCode_[24]);
  set(21, (endMs >> 8) & 255);
  set(26, endMs & 255);
  set(29, 14);
  set(30, (startMs >> 24) & 255);
  set(31, (startMs >> 16) & 255);
  set(33, (startMs >> 8) & 255);
  set(34, startMs & 255);  // m
  set(35, 3);
  set(36, endMs >> 32);  // p
  set(37, 1);
  set(38, startMs >> 32);  // q
  set(39, 1);
  set(40, browserLen_);
  // constants
  set(2, 0); set(3, 0); set(4, 0); set(5, 0);
  set(9, 0); set(12, 0); set(13, 0); set(14, 0);
  set(16, 0); set(22, 0); set(23, 0); set(24, 0); set(25, 0);
  set(27, 0); set(28, 0); set(32, 0);
  set(41, 0); set(42, 0); set(43, 0);

  // XOR checksum over the 44 bytes.
  uint8_t check = 0;
  for (int i = 0; i < 44; ++i) check ^= a[i];

#ifdef ABOGUS_TEST
  if (verbose_) {
    std::string list4;
    for (int i = 0; i < 44; ++i) {
      char buf[8];
      snprintf(buf, sizeof(buf), "%s%u", i ? "," : "", (unsigned)a[i]);
      list4 += buf;
    }
    printf("list4: %s\n", list4.c_str());
    printf("check: %02x\n", (unsigned)check);
  }
#endif

  // Assemble: a(44) + browser_code + check
  std::string payload(reinterpret_cast<const char*>(a), 44);
  payload += browser_;
  payload += char(check);

  const std::string string2 = rc4(payload, std::string("y"));
#ifdef ABOGUS_TEST
  if (verbose_) printf("string2: %s\n", hexBytes(string2).c_str());
#endif
  return generateResult(string1 + string2, kAlphabetS4);
}

#ifdef ABOGUS_TEST
std::string Abogus::debugDump(const std::string& urlParams) {
  verbose_ = true;
  printf("ua_code: ");
  for (int i = 0; i < 32; ++i) printf("%02x", (unsigned)uaCode_[i]);
  printf("\n");
  printf("browser: %s\n", browser_.c_str());
  printf("browser_len: %u\n", (unsigned)browserLen_);
  printf("url_params: %s\n", urlParams.c_str());
  const std::string sig = generateABogus(urlParams);
  verbose_ = false;
  return sig;
}
#endif

}  // namespace fanqie
