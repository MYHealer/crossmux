#include "MiPlay.h"
#include "MiPlayInternal.h"

#if defined(ESP_PLATFORM)

// Protocol core ported from MYHealer/esp-miply-1.85touch/components/miplay/miplay.c
// Adapted for CrossMux:
//   - Per-session crypto IV / seq state; all encrypted/plain sends serialize on s_sendMutex.
//   - Owned-socket lifecycle: each socket is closed only by its owning task; stop signals
//     via shared::running / mediaGeneration and bounded SO_RCVTIMEO / select timeouts.
//   - Large RX / TX scratch / AAC / PCM buffers live in PSRAM (reused across sessions).
//   - Media decode inline: RTP -> TS demux (PID 0x1100) -> PES AES-128-CBC -> Helix AAC
//     -> mono mixdown -> 16 kHz resample -> CrossMux PCM ring -> HalAudioOutput.

#include <Arduino.h>
#include <Logging.h>
#include <WiFi.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <mbedtls/aes.h>
#include <mbedtls/md.h>
#include <mdns.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>

#include "helix/aacdec.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace miplay::net {
namespace {

using namespace miplay::shared;

constexpr char TAG[] = "MIPLAY";
constexpr uint16_t kControlPort = 8899;
constexpr uint16_t kCoapPort = 56666;
constexpr uint16_t kLanPort = 5355;
constexpr uint16_t kLyraMdnsPort = 5353;
const char* const kDeviceDisplayName = "CrossMux";

constexpr char kDevField[] = "2";
constexpr char kSecField[] = "2";
constexpr char kVersionField[] = "196608";
constexpr char kReceiverVersion[] = "2.1.5071614";

constexpr uint8_t kFrameMagic = 0x24;
constexpr size_t kFrameHdrLen = 9;
constexpr uint32_t kMaxPayload = 153600;  // 150 KiB (SetMediaInfo may embed cover data)
constexpr size_t kRxCap = kMaxPayload + kFrameHdrLen;

constexpr uint16_t kCmdOpenDevice = 0x0000;
constexpr uint16_t kCmdPause = 0x0004;
constexpr uint16_t kCmdResume = 0x0006;
constexpr uint16_t kCmdSetVolume = 0x000C;
constexpr uint16_t kCmdGetVolume = 0x000E;
constexpr uint16_t kCmdSetMediaInfo = 0x0012;
constexpr uint16_t kCmdSetMediaInfoAck = 0x0013;
constexpr uint16_t kCmdGetMediaInfo = 0x0014;
constexpr uint16_t kCmdGetMediaInfoAck = 0x0015;
constexpr uint16_t kCmdHeartbeat = 0x001A;
constexpr uint16_t kCmdHeartbeatAck = 0x001B;
constexpr uint16_t kCmdGetState = 0x001C;
constexpr uint16_t kCmdGetDeviceInfo = 0x001E;
constexpr uint16_t kCmdNotify = 0x0022;
constexpr uint16_t kCmdSafetyChallenge = 0x0028;
constexpr uint16_t kCmdSafetyAck = 0x0029;
constexpr uint16_t kCmdGetMirrorMode = 0x0034;
constexpr uint16_t kCmdNativeVersion = 0x0036;
constexpr uint16_t kCmdNativeVersionAck = 0x0037;
constexpr uint16_t kCmdSetPlaySource = 0x0040;
constexpr uint16_t kCmdSetPosition = 0x0056;
constexpr uint16_t kCmdSetLocalDevInfo = 0x0058;
constexpr uint16_t kCmdSetMediaState = 0x005E;
constexpr uint16_t kCmdSafetyInfo = 0x1400;
constexpr uint16_t kCmdSafetyInfoAck = 0x1401;
constexpr uint16_t kCmdSafetyAuth = 0x1402;
constexpr uint16_t kCmdSafetyAuthAck = 0x1403;

constexpr size_t kSafetyHdrLen = 9;
constexpr uint8_t kSafetyVersion = 1;
constexpr uint8_t kSafetyFlags = 0xE0;
constexpr uint8_t kSafetyValueType = 30;

constexpr size_t kTsSize = 188;
constexpr uint8_t kTsSync = 0x47;
constexpr uint16_t kTargetPid = 0x1100;
constexpr int kEncryptPrefix = 256;
constexpr size_t kAacBufCap = 64 * 1024;
constexpr int kRtspBufSize = 4096;

// ---------------------------------------------------------------------------
// Runtime state (allocated once in PSRAM where large; never freed while powered)
// ---------------------------------------------------------------------------

SemaphoreHandle_t s_sendMutex = nullptr;  // guards TCP writes + sess->encIv/notifySeq + activeSession
uint8_t* s_encBuf = nullptr;              // kMaxPayload + 64 (touched only under s_sendMutex)
uint8_t* s_envBuf = nullptr;              // 2064 bytes (touched only under s_sendMutex)
std::atomic<int> s_tasksAlive{0};
std::atomic<uint32_t> s_mediaGen{0};
std::atomic<int> s_rtspActiveGen{0};
portMUX_TYPE s_rtspMux = portMUX_INITIALIZER_UNLOCKED;

int s_listenSock = -1;
int s_lanSock = -1;
bool s_mdnsOwnedByUs = false;

uint8_t s_mac[6] = {};
char s_deviceId[16] = {};  // last 4 MAC bytes uppercase hex
char s_instName[48] = {};  // CrossMux(<10-char base64url sha256>)
char s_idhash[8] = {};     // base64_std(3-char short id)
char s_appsdata[16] = "gQAEBIMiww==";
char s_macB64[12] = {};
char s_lyraAppdata[96] = {};
char s_lanHostname[32] = {};

struct Session {
  bool inUse = false;
  int sock = -1;
  uint32_t peerIp = 0;    // raw s_addr (network byte order)
  uint16_t peerPort = 0;  // host byte order
  uint8_t aesKey[16] = {};
  uint8_t encIv[16] = {};
  uint8_t decIv[16] = {};
  char authKey[33] = {};  // 32 hex chars (HMAC key for full 32 chars)
  char authMsg[33] = {};  // 32 hex chars + NUL
  bool hasSessionKey = false;
  uint16_t notifySeq = 8;
  bool authenticated = false;
  bool mediaOpened = false;
  bool mediaInfoNotifySent = false;
  bool challengeSent = false;
  bool pendingAckValid = false;
  uint16_t pendingAckSeq = 0;
  char pendingAckHex[65] = {};
  uint8_t* rxBuf = nullptr;  // PSRAM ring, allocated once
  size_t rxUsed = 0;
};

Session s_sessions[3];
Session* s_activeSession = nullptr;  // accessed under s_sendMutex

char s_rtspHostSaved[64] = {};
int s_rtspPortSaved = 0;
std::atomic<bool> s_mediaRestartPending{false};

// Position cadence hint (protected by stateMutex where read/written)
int64_t s_posHintLastMs = -1;
int64_t s_posHintLastRxUs = 0;
uint32_t s_posHintGen = 0;
uint8_t s_posHintStalledTicks = 0;

void* psramAlloc(size_t size) {
  void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = malloc(size);
  return p;
}

uint32_t be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

uint64_t be64(const uint8_t* p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
  return v;
}

void pushU16(uint8_t* p, size_t& o, uint16_t v) {
  p[o++] = static_cast<uint8_t>(v >> 8);
  p[o++] = static_cast<uint8_t>(v & 0xFF);
}

void pushU32(uint8_t* p, size_t& o, uint32_t v) {
  p[o++] = static_cast<uint8_t>((v >> 24) & 0xFF);
  p[o++] = static_cast<uint8_t>((v >> 16) & 0xFF);
  p[o++] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[o++] = static_cast<uint8_t>(v & 0xFF);
}

void pushLabel(uint8_t* p, size_t& o, const char* label) {
  size_t len = strlen(label);
  if (len > 63) len = 63;
  p[o++] = static_cast<uint8_t>(len);
  memcpy(p + o, label, len);
  o += len;
}

void pushPtr(uint8_t* p, size_t& o, uint16_t offset) {
  const uint16_t v = static_cast<uint16_t>(0xC000 | (offset & 0x3FFF));
  p[o++] = static_cast<uint8_t>(v >> 8);
  p[o++] = static_cast<uint8_t>(v & 0xFF);
}

void hexLower(const uint8_t* src, size_t len, char* dst) {
  static const char h[] = "0123456789abcdef";
  for (size_t i = 0; i < len; ++i) {
    dst[i * 2] = h[src[i] >> 4];
    dst[i * 2 + 1] = h[src[i] & 0x0F];
  }
  dst[len * 2] = '\0';
}

void md5Raw(const void* data, size_t len, uint8_t out[16]) {
  mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_MD5), static_cast<const uint8_t*>(data), len, out);
}

void md5Hex(const void* data, size_t len, char out[33]) {
  uint8_t digest[16];
  md5Raw(data, len, digest);
  hexLower(digest, 16, out);
}

void hmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* msg, size_t msgLen, uint8_t out[32]) {
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, keyLen, msg, msgLen, out);
}

size_t b64Encode(const uint8_t* in, size_t len, char* out, size_t outCap) {
  static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  size_t i = 0;
  for (; i + 2 < len; i += 3) {
    if (o + 4 >= outCap) return o;
    const uint32_t v = (static_cast<uint32_t>(in[i]) << 16) | (static_cast<uint32_t>(in[i + 1]) << 8) | in[i + 2];
    out[o++] = tab[(v >> 18) & 63];
    out[o++] = tab[(v >> 12) & 63];
    out[o++] = tab[(v >> 6) & 63];
    out[o++] = tab[v & 63];
  }
  const size_t rem = len - i;
  if (rem == 1 && o + 4 < outCap) {
    const uint32_t v = static_cast<uint32_t>(in[i]) << 16;
    out[o++] = tab[(v >> 18) & 63];
    out[o++] = tab[(v >> 12) & 63];
    out[o++] = '=';
    out[o++] = '=';
  } else if (rem == 2 && o + 4 < outCap) {
    const uint32_t v = (static_cast<uint32_t>(in[i]) << 16) | (static_cast<uint32_t>(in[i + 1]) << 8);
    out[o++] = tab[(v >> 18) & 63];
    out[o++] = tab[(v >> 12) & 63];
    out[o++] = tab[(v >> 6) & 63];
    out[o++] = '=';
  }
  if (o < outCap) out[o] = '\0';
  return o;
}

bool sendAllRaw(int sock, const void* data, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  size_t sent = 0;
  while (sent < len) {
    const int n = send(sock, p + sent, len - sent, MSG_NOSIGNAL);
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

// ---------------------------------------------------------------------------
// AES-128-CBC (manual block chaining; updates caller's IV in place)
// ---------------------------------------------------------------------------

bool aesCbc(const uint8_t* key, uint8_t* iv, const uint8_t* input, uint8_t* output, size_t len, bool encrypt) {
  if (len % 16 != 0) return false;
  mbedtls_aes_context ctx;
  mbedtls_aes_init(&ctx);
  if (encrypt ? (mbedtls_aes_setkey_enc(&ctx, key, 128) != 0) : (mbedtls_aes_setkey_dec(&ctx, key, 128) != 0)) {
    mbedtls_aes_free(&ctx);
    return false;
  }
  uint8_t ivCopy[16];
  memcpy(ivCopy, iv, 16);
  for (size_t i = 0; i < len; i += 16) {
    uint8_t block[16];
    if (encrypt) {
      for (int j = 0; j < 16; ++j) block[j] = input[i + j] ^ ivCopy[j];
      mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, block, output + i);
      memcpy(ivCopy, output + i, 16);
    } else {
      mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_DECRYPT, input + i, block);
      for (int j = 0; j < 16; ++j) output[i + j] = block[j] ^ ivCopy[j];
      memcpy(ivCopy, input + i, 16);
    }
  }
  memcpy(iv, ivCopy, 16);
  mbedtls_aes_free(&ctx);
  return true;
}

uint32_t crcTableEntry(uint8_t index) {
  uint32_t value = static_cast<uint32_t>(index) << 24;
  for (int i = 0; i < 8; ++i) {
    value = (value & 0x80000000UL) ? ((value << 1) ^ 0x04C11DB7UL) : (value << 1);
  }
  return __builtin_bswap32(value);
}

uint32_t safetyIntegrity(const uint8_t* data, size_t len) {
  uint32_t crc = 0xFFFFFFFFUL;
  for (size_t i = 0; i < len; ++i) {
    const uint8_t idx = static_cast<uint8_t>((crc & 0xFF) ^ data[i]);
    crc = crcTableEntry(idx) ^ (crc >> 8);
  }
  return crc;
}

int safetyEncrypt(const uint8_t* plaintext, size_t ptLen, const uint8_t* key, uint8_t* iv, uint8_t* out,
                  size_t outMax) {
  const int padLen = 16 - static_cast<int>(ptLen % 16);
  const size_t paddedLen = ptLen + static_cast<size_t>(padLen);
  if (kSafetyHdrLen + paddedLen > outMax) return 0;

  uint8_t* ct = out + kSafetyHdrLen;
  if (ptLen > 0 && plaintext) memcpy(ct, plaintext, ptLen);
  memset(ct + ptLen, 0, static_cast<size_t>(padLen));
  if (!aesCbc(key, iv, ct, ct, paddedLen, true)) return 0;

  const uint32_t crc = safetyIntegrity(ct, paddedLen);
  out[0] = 0x00;
  out[1] = 0x07;
  out[2] = kSafetyVersion;
  out[3] = kSafetyFlags;
  out[4] = static_cast<uint8_t>(padLen);
  out[5] = static_cast<uint8_t>((crc >> 24) & 0xFF);
  out[6] = static_cast<uint8_t>((crc >> 16) & 0xFF);
  out[7] = static_cast<uint8_t>((crc >> 8) & 0xFF);
  out[8] = static_cast<uint8_t>(crc & 0xFF);
  return static_cast<int>(kSafetyHdrLen + paddedLen);
}

int safetyDecrypt(const uint8_t* data, size_t dataLen, const uint8_t* key, uint8_t* iv, uint8_t* out, size_t outMax) {
  if (dataLen < kSafetyHdrLen) return -1;
  if (data[0] != 0x00 || data[1] != 0x07 || data[2] != kSafetyVersion || !(data[3] & 0x80)) return -1;
  const int padLen = (data[3] & 0x40) ? data[4] : 0;
  const uint32_t expectedCrc = be32(data + 5);
  const size_t ctLen = dataLen - kSafetyHdrLen;
  if (ctLen == 0 || ctLen % 16 != 0 || padLen > static_cast<int>(ctLen)) return -1;
  if (safetyIntegrity(data + kSafetyHdrLen, ctLen) != expectedCrc) return -1;
  const size_t ptLen = ctLen - static_cast<size_t>(padLen);
  // out buffer is always allocated with dataLen capacity, so ctLen <= dataLen fits.
  if (ptLen > outMax || ctLen > dataLen) return -1;
  if (!aesCbc(key, iv, data + kSafetyHdrLen, out, ctLen, false)) return -1;
  for (size_t i = ptLen; i < ctLen; ++i) {
    if (out[i] != 0) return -1;
  }
  return static_cast<int>(ptLen);
}

size_t envelopeEncode(bool isAck, const uint8_t* payload, uint32_t plen, uint8_t* out, size_t outMax) {
  const char* tag = isAck ? "ack" : "cmd";
  const size_t total = 1 + 3 + 4 + 1 + plen;
  if (total > outMax || plen > 255) return 0;
  size_t o = 0;
  out[o++] = 3;
  memcpy(out + o, tag, 3);
  o += 3;
  out[o++] = kSafetyValueType;  // u32 LE 30
  out[o++] = 0x00;
  out[o++] = 0x00;
  out[o++] = 0x00;
  out[o++] = static_cast<uint8_t>(plen);
  memcpy(out + o, payload, plen);
  o += plen;
  return o;
}

// Precondition for the *Locked helpers: caller already holds s_sendMutex.
// s_encBuf and s_envBuf are touched ONLY with s_sendMutex held -> no extra lock needed.

bool sendRawLocked(int sock, uint16_t cmd, uint16_t seq, const uint8_t* payload, uint32_t plen) {
  uint8_t hdr[kFrameHdrLen] = {kFrameMagic,
                               static_cast<uint8_t>((cmd >> 8) & 0xFF),
                               static_cast<uint8_t>(cmd & 0xFF),
                               static_cast<uint8_t>((seq >> 8) & 0xFF),
                               static_cast<uint8_t>(seq & 0xFF),
                               static_cast<uint8_t>((plen >> 24) & 0xFF),
                               static_cast<uint8_t>((plen >> 16) & 0xFF),
                               static_cast<uint8_t>((plen >> 8) & 0xFF),
                               static_cast<uint8_t>(plen & 0xFF)};
  bool ok = sendAllRaw(sock, hdr, sizeof(hdr));
  if (ok && plen > 0 && payload) ok = sendAllRaw(sock, payload, plen);
  return ok;
}

int sendPlainCmd(Session* sess, uint16_t cmd, uint16_t seq, const uint8_t* payload, uint32_t plen) {
  if (!sess || sess->sock < 0) return -1;
  if (!xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000))) return -1;
  const bool ok = sendRawLocked(sess->sock, cmd, seq, payload, plen);
  xSemaphoreGive(s_sendMutex);
  return ok ? static_cast<int>(kFrameHdrLen + plen) : -1;
}

int sendEncryptedLocked(Session* sess, uint16_t cmd, uint16_t seq, const uint8_t* payload, uint32_t plen) {
  if (!sess || sess->sock < 0 || !sess->hasSessionKey || !s_encBuf || plen > kMaxPayload) return -1;
  const int sdLen = safetyEncrypt(payload, plen, sess->aesKey, sess->encIv, s_encBuf, kMaxPayload + 64);
  if (sdLen <= 0) return -1;
  return sendRawLocked(sess->sock, cmd, seq, s_encBuf, static_cast<uint32_t>(sdLen)) ? 1 : -1;
}

int sendEncryptedCmd(Session* sess, uint16_t cmd, uint16_t seq, const uint8_t* payload, uint32_t plen) {
  if (!xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000))) return -1;
  const int ret = sendEncryptedLocked(sess, cmd, seq, payload, plen);
  xSemaphoreGive(s_sendMutex);
  return ret;
}

uint16_t nextNotifySeqLocked(Session* sess) {
  if (sess->notifySeq < 8) sess->notifySeq = 8;
  const uint16_t seq = sess->notifySeq;
  sess->notifySeq = (seq == 0xFFFF) ? 8 : static_cast<uint16_t>(seq + 1);
  return seq;
}

int sendEncryptedAutoSeq(Session* sess, uint16_t cmd, const uint8_t* payload, uint32_t plen) {
  if (!xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000))) return -1;
  const uint16_t seq = nextNotifySeqLocked(sess);
  const int ret = sendEncryptedLocked(sess, cmd, seq, payload, plen);
  xSemaphoreGive(s_sendMutex);
  return ret;
}

int sendPlainEnvelope(Session* sess, uint16_t cmd16, uint16_t seq, const uint8_t* payload, uint32_t plen) {
  if (plen > 2048) return -1;
  uint8_t envLocal[2064];
  const size_t elen = envelopeEncode(true, payload, plen, envLocal, sizeof(envLocal));
  if (elen == 0) return -1;
  return sendPlainCmd(sess, cmd16, seq, envLocal, static_cast<uint32_t>(elen));
}

int sendEncryptedEnvelope(Session* sess, uint16_t cmd16, uint16_t seq, bool isAck, const uint8_t* payload,
                          uint32_t plen) {
  if (plen > 2048 || !s_envBuf) return -1;
  if (!xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000))) return -1;
  const size_t elen = envelopeEncode(isAck, payload, plen, s_envBuf, 2064);
  const int ret = (elen > 0) ? sendEncryptedLocked(sess, cmd16, seq, s_envBuf, static_cast<uint32_t>(elen)) : -1;
  xSemaphoreGive(s_sendMutex);
  return ret;
}

// ---------------------------------------------------------------------------
// Task lifecycle accounting
// ---------------------------------------------------------------------------

struct TaskAliveGuard {
  TaskAliveGuard() { s_tasksAlive.fetch_add(1, std::memory_order_acq_rel); }
  ~TaskAliveGuard() { s_tasksAlive.fetch_sub(1, std::memory_order_acq_rel); }
};

// ---------------------------------------------------------------------------
// Device identity + mDNS + LAN discovery (from speaker miplay.c)
// ---------------------------------------------------------------------------

uint32_t localIpv4SAddr() {
  const IPAddress ip = WiFi.localIP();
  const uint32_t hostOrder = (static_cast<uint32_t>(ip[0]) << 24) | (static_cast<uint32_t>(ip[1]) << 16) |
                             (static_cast<uint32_t>(ip[2]) << 8) | static_cast<uint32_t>(ip[3]);
  if (hostOrder == 0) return htonl(0x7F000001UL);
  return htonl(hostOrder);
}

void ipv4Octets(uint32_t sAddr, uint8_t out[4]) {
  memcpy(out, &sAddr, 4);  // network byte order on little-endian S3
}

void initIdentity() {
  esp_read_mac(s_mac, ESP_MAC_WIFI_STA);
  snprintf(s_deviceId, sizeof(s_deviceId), "%02X%02X%02X%02X", s_mac[2], s_mac[3], s_mac[4], s_mac[5]);

  uint8_t sha[32];
  mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), reinterpret_cast<const uint8_t*>(s_deviceId),
             strlen(s_deviceId), sha);
  static const char b64url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  const uint32_t v0 = (static_cast<uint32_t>(sha[0]) << 16) | (static_cast<uint32_t>(sha[1]) << 8) | sha[2];
  char shortId[4];
  shortId[0] = b64url[(v0 >> 18) & 63];
  shortId[1] = b64url[(v0 >> 12) & 63];
  shortId[2] = b64url[(v0 >> 6) & 63];
  shortId[3] = '\0';
  b64Encode(reinterpret_cast<const uint8_t*>(shortId), 3, s_idhash, sizeof(s_idhash));

  char suffix[11] = {};
  for (int i = 0; i < 10; ++i) {
    const int byteIdx = (i * 6) / 8;
    const int bitOff = (i * 6) % 8;
    uint32_t val = static_cast<uint32_t>(sha[byteIdx]) << 16;
    if (byteIdx + 1 < 32) val |= static_cast<uint32_t>(sha[byteIdx + 1]) << 8;
    if (byteIdx + 2 < 32) val |= sha[byteIdx + 2];
    suffix[i] = b64url[(val >> (18 - bitOff)) & 63];
  }
  suffix[10] = '\0';
  snprintf(s_instName, sizeof(s_instName), "CrossMux(%s)", suffix);
  snprintf(s_lanHostname, sizeof(s_lanHostname), "miplay-%02X%02X%02X", s_mac[3], s_mac[4], s_mac[5]);

  memcpy(s_appsdata, "gQAEBIMiww==", 13);
  b64Encode(s_mac, 6, s_macB64, sizeof(s_macB64));

  uint8_t appdata[64];
  int ad = 0;
  appdata[ad++] = 0x00;
  appdata[ad++] = 0x40;
  appdata[ad++] = 0x03;  // TV device type (0x03) — opens phone MiLink audio/remote panel
  appdata[ad++] = s_mac[2];
  appdata[ad++] = s_mac[3];
  appdata[ad++] = s_mac[4];
  appdata[ad++] = s_mac[5];
  static const uint8_t fixed[] = {
      0x00, 0x05, 0x19, 0x24, 0x10, 0x01, 0x03, 0x0a, 0x03, 0x01, 0xda, 0xae, 0x01, 0x01, 0x80, 0x02,
  };
  memcpy(appdata + ad, fixed, sizeof(fixed));
  ad += sizeof(fixed);
  const size_t nameLen = strlen(kDeviceDisplayName);
  appdata[ad++] = static_cast<uint8_t>(nameLen);
  memcpy(appdata + ad, kDeviceDisplayName, nameLen);
  ad += static_cast<int>(nameLen);
  appdata[ad++] = 0x25;
  appdata[ad++] = 0x01;
  appdata[ad++] = 0x03;
  b64Encode(appdata, static_cast<size_t>(ad), s_lyraAppdata, sizeof(s_lyraAppdata));
}

bool buildLyraTxt(char debugInfo[128], char tsStr[24], mdns_txt_item_t outTxt[5]) {
  const uint32_t ipS = localIpv4SAddr();
  uint8_t ip[4];
  ipv4Octets(ipS, ip);
  char enc1[8] = {}, enc2[8] = {};
  for (int seg = 0; seg < 2; ++seg) {
    char tmp[8];
    snprintf(tmp, sizeof(tmp), "%u", seg == 0 ? ip[1] : ip[2]);
    char* dst = seg == 0 ? enc1 : enc2;
    int oi = 0;
    for (int ci = 0; tmp[ci]; ++ci) dst[oi++] = (tmp[ci] >= '0' && tmp[ci] <= '9') ? ('#' + (tmp[ci] - '0')) : tmp[ci];
    dst[oi] = '\0';
  }
  snprintf(debugInfo, 128, "{msg:reply, ifname:STA, v4:%u.%s.%s.%u}", ip[0], enc1, enc2, ip[3]);
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const long long tsMs = static_cast<long long>(tv.tv_sec) * 1000LL + tv.tv_usec / 1000;
  snprintf(tsStr, 24, "%lld", tsMs);

  outTxt[0] = {"AppData", s_lyraAppdata};
  outTxt[1] = {"MediumType", "8192"};
  outTxt[2] = {"CH", "0"};
  outTxt[3] = {"DebugInfo", debugInfo};
  outTxt[4] = {"TS", tsStr};
  return true;
}

void registerMdnsServices() {
  const esp_err_t initErr = mdns_init();
  if (initErr == ESP_OK)
    s_mdnsOwnedByUs = true;
  else if (initErr == ESP_ERR_INVALID_STATE)
    s_mdnsOwnedByUs = false;  // already running (e.g. MDNS.begin)
  else
    LOG_INF(TAG, "mdns_init returned %s", esp_err_to_name(initErr));
  mdns_hostname_set(s_deviceId);

  mdns_txt_item_t miconTxt[] = {
      {"version", kVersionField},   {"apps", "[5]"},          {"flags", "CgE="},
      {"name", kDeviceDisplayName}, {"idHash", s_idhash},     {"dev", kDevField},
      {"sec", kSecField},           {"appsData", s_appsdata}, {"mac", s_macB64},
  };
  esp_err_t err = mdns_service_add_for_host(s_instName, "_mi-connect", "_udp", s_deviceId, kCoapPort, miconTxt,
                                            sizeof(miconTxt) / sizeof(miconTxt[0]));
  if (err != ESP_OK) LOG_INF(TAG, "_mi-connect mDNS add failed: %s", esp_err_to_name(err));

  char debugInfo[128], tsStr[24];
  mdns_txt_item_t lyraTxt[5];
  buildLyraTxt(debugInfo, tsStr, lyraTxt);
  err = mdns_service_add_for_host(s_deviceId, "_lyra-mdns", "_udp", s_deviceId, kLyraMdnsPort, lyraTxt, 5);
  if (err != ESP_OK) LOG_INF(TAG, "_lyra-mdns mDNS add failed: %s", esp_err_to_name(err));
}

// Static DNS qnames
const uint8_t kServiceQNameLan[] = {
    0x0b, '_', 'm', 'i', 'p', 'l',  'a', 'y', '_', 'l', 'a', 'n',
    0x04, '_', 't', 'c', 'p', 0x05, 'l', 'o', 'c', 'a', 'l', 0x00,
};
const uint8_t kServiceQNameMicon[] = {
    0x0b, '_', 'm', 'i', '-', 'c',  'o', 'n', 'n', 'e', 'c', 't',
    0x04, '_', 'u', 'd', 'p', 0x05, 'l', 'o', 'c', 'a', 'l', 0x00,
};
const uint8_t kServiceQNameLyra[] = {
    0x0a, '_', 'l', 'y', 'r',  'a', '-', 'm', 'd', 'n', 's',  0x04,
    '_',  'u', 'd', 'p', 0x05, 'l', 'o', 'c', 'a', 'l', 0x00,
};

size_t buildLanPacket(uint8_t* p, bool isUnicast) {
  size_t o = 0;
  const uint32_t ipS = localIpv4SAddr();
  uint8_t ip[4];
  ipv4Octets(ipS, ip);
  const uint16_t recClass = 0x8001;
  const uint32_t ttl = isUnicast ? 10 : 60;

  pushU16(p, o, 0x0000);
  pushU16(p, o, 0x8400);
  pushU16(p, o, 0);
  pushU16(p, o, 1);
  pushU16(p, o, 0);
  pushU16(p, o, 3);

  const uint16_t serviceOff = static_cast<uint16_t>(o);
  memcpy(p + o, kServiceQNameLan, sizeof(kServiceQNameLan));
  o += sizeof(kServiceQNameLan);
  pushU16(p, o, 12);
  pushU16(p, o, 1);
  pushU32(p, o, ttl);
  pushU16(p, o, static_cast<uint16_t>(strlen(s_instName) + 3));
  const uint16_t instOff = static_cast<uint16_t>(o);
  pushLabel(p, o, s_instName);
  pushPtr(p, o, serviceOff);

  pushPtr(p, o, instOff);
  pushU16(p, o, 33);
  pushU16(p, o, recClass);
  pushU32(p, o, ttl);
  const size_t srvLenPos = o;
  pushU16(p, o, 0);
  const size_t srvRdata = o;
  pushU16(p, o, 0);
  pushU16(p, o, 0);
  pushU16(p, o, kControlPort);
  const uint16_t hostOff = static_cast<uint16_t>(o);
  pushLabel(p, o, s_lanHostname);
  p[o++] = 0x05;
  memcpy(p + o, "local", 5);
  o += 5;
  p[o++] = 0x00;
  const uint16_t srvLen = static_cast<uint16_t>(o - srvRdata);
  p[srvLenPos] = static_cast<uint8_t>(srvLen >> 8);
  p[srvLenPos + 1] = static_cast<uint8_t>(srvLen & 0xFF);

  pushPtr(p, o, instOff);
  pushU16(p, o, 16);
  pushU16(p, o, recClass);
  pushU32(p, o, ttl);
  char appdataJson[256];
  char idhashLan[4];
  for (int i = 0; i < 3; ++i) {
    const char c = s_idhash[i];
    idhashLan[i] = (c == '+') ? '-' : ((c == '/') ? '_' : c);
  }
  idhashLan[3] = '\0';
  const int32_t stableId =
      static_cast<int32_t>((static_cast<uint32_t>(s_mac[2]) << 24) | (static_cast<uint32_t>(s_mac[3]) << 16) |
                           (static_cast<uint32_t>(s_mac[4]) << 8) | s_mac[5]) &
      0x7FFFFFFF;
  snprintf(appdataJson, sizeof(appdataJson),
           "{\"supportLyra\":true,\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"ID\":%ld,\"type\":3,"
           "\"idhash\":\"%s\",\"extraAbility\":0}",
           s_mac[0], s_mac[1], s_mac[2], s_mac[3], s_mac[4], s_mac[5], static_cast<long>(stableId), idhashLan);
  char txtRec[280];
  int tl = snprintf(txtRec, sizeof(txtRec), "appdata=%s", appdataJson);
  if (tl > 255) tl = 255;
  pushU16(p, o, static_cast<uint16_t>(tl + 1));
  p[o++] = static_cast<uint8_t>(tl);
  memcpy(p + o, txtRec, static_cast<size_t>(tl));
  o += static_cast<size_t>(tl);

  pushPtr(p, o, hostOff);
  pushU16(p, o, 1);
  pushU16(p, o, recClass);
  pushU32(p, o, ttl);
  pushU16(p, o, 4);
  p[o++] = ip[0];
  p[o++] = ip[1];
  p[o++] = ip[2];
  p[o++] = ip[3];
  return o;
}

size_t buildMdnsAnnounce(uint8_t* p, size_t pSize, const uint8_t* svcQname, size_t svcQnameLen, const char* instance,
                         uint16_t port, const mdns_txt_item_t* txt, size_t txtCount) {
  size_t o = 0;
  const uint32_t ipS = localIpv4SAddr();
  uint8_t ip[4];
  ipv4Octets(ipS, ip);

  pushU16(p, o, 0x0000);
  pushU16(p, o, 0x8400);
  pushU16(p, o, 0);
  pushU16(p, o, 1);
  pushU16(p, o, 0);
  pushU16(p, o, 3);

  const uint16_t svcOff = static_cast<uint16_t>(o);
  memcpy(p + o, svcQname, svcQnameLen);
  o += svcQnameLen;
  pushU16(p, o, 12);
  pushU16(p, o, 0x8001);
  pushU32(p, o, 120);
  pushU16(p, o, static_cast<uint16_t>(strlen(instance) + 3));
  const uint16_t instOff = static_cast<uint16_t>(o);
  pushLabel(p, o, instance);
  pushPtr(p, o, svcOff);

  pushPtr(p, o, instOff);
  pushU16(p, o, 33);
  pushU16(p, o, 0x8001);
  pushU32(p, o, 120);
  const size_t srvLenPos = o;
  pushU16(p, o, 0);
  const size_t srvStart = o;
  pushU16(p, o, 0);
  pushU16(p, o, 0);
  pushU16(p, o, port);
  const uint16_t hostOff = static_cast<uint16_t>(o);
  pushLabel(p, o, s_deviceId);
  p[o++] = 0x05;
  memcpy(p + o, "local", 5);
  o += 5;
  p[o++] = 0x00;
  const uint16_t srvLen = static_cast<uint16_t>(o - srvStart);
  p[srvLenPos] = static_cast<uint8_t>(srvLen >> 8);
  p[srvLenPos + 1] = static_cast<uint8_t>(srvLen & 0xFF);

  pushPtr(p, o, instOff);
  pushU16(p, o, 16);
  pushU16(p, o, 0x8001);
  pushU32(p, o, 120);
  const size_t txtLenPos = o;
  pushU16(p, o, 0);
  const size_t txtStart = o;
  for (size_t i = 0; i < txtCount; ++i) {
    const size_t kl = strlen(txt[i].key);
    const char* val = txt[i].value ? txt[i].value : "";
    const size_t vl = strlen(val);
    const size_t slen = kl + 1 + vl;
    if (slen > 255 || o + 1 + slen > pSize - 64) break;
    p[o++] = static_cast<uint8_t>(slen);
    memcpy(p + o, txt[i].key, kl);
    o += kl;
    p[o++] = '=';
    memcpy(p + o, val, vl);
    o += vl;
  }
  const uint16_t txtLen = static_cast<uint16_t>(o - txtStart);
  p[txtLenPos] = static_cast<uint8_t>(txtLen >> 8);
  p[txtLenPos + 1] = static_cast<uint8_t>(txtLen & 0xFF);

  pushPtr(p, o, hostOff);
  pushU16(p, o, 1);
  pushU16(p, o, 0x8001);
  pushU32(p, o, 120);
  pushU16(p, o, 4);
  p[o++] = ip[0];
  p[o++] = ip[1];
  p[o++] = ip[2];
  p[o++] = ip[3];
  return o;
}

void sendMdnsBurst() {
  const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  if (sock < 0) return;
  int ttl = 255;
  setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = htons(5353);
  dst.sin_addr.s_addr = inet_addr("224.0.0.251");

  uint8_t pkt[1024];
  mdns_txt_item_t miconTxt[] = {
      {"version", kVersionField},   {"apps", "[5]"},          {"flags", "CgE="},
      {"name", kDeviceDisplayName}, {"idHash", s_idhash},     {"dev", kDevField},
      {"sec", kSecField},           {"appsData", s_appsdata}, {"mac", s_macB64},
  };
  size_t n = buildMdnsAnnounce(pkt, sizeof(pkt), kServiceQNameMicon, sizeof(kServiceQNameMicon), s_instName, kCoapPort,
                               miconTxt, 9);
  sendto(sock, pkt, n, 0, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));

  char debugInfo[128], tsStr[24];
  mdns_txt_item_t lyraTxt[5];
  buildLyraTxt(debugInfo, tsStr, lyraTxt);
  n = buildMdnsAnnounce(pkt, sizeof(pkt), kServiceQNameLyra, sizeof(kServiceQNameLyra), s_deviceId, kLyraMdnsPort,
                        lyraTxt, 5);
  sendto(sock, pkt, n, 0, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
  close(sock);
}

void mdnsAnnounceTaskBody() {
  uint32_t lastAnnounce = 0;
  bool firstDone = false;
  while (shared::running.load(std::memory_order_acquire)) {
    const uint32_t now = millis();
    if ((!firstDone && now > 2500) || (now - lastAnnounce >= 30000UL)) {
      sendMdnsBurst();
      lastAnnounce = now;
      firstDone = true;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

void lanTaskBody() {
  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
  if (sock < 0) return;
  int reuse = 1;
  setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  struct sockaddr_in bindAddr;
  memset(&bindAddr, 0, sizeof(bindAddr));
  bindAddr.sin_family = AF_INET;
  bindAddr.sin_port = htons(kLanPort);
  bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(sock, reinterpret_cast<struct sockaddr*>(&bindAddr), sizeof(bindAddr)) < 0) {
    close(sock);
    return;
  }

  struct ip_mreq mreq;
  mreq.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
  mreq.imr_interface.s_addr = localIpv4SAddr();
  setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
  uint8_t mcastLoop = 0;
  setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &mcastLoop, sizeof(mcastLoop));
  int mcastTtl = 255;
  setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &mcastTtl, sizeof(mcastTtl));
  struct timeval tv = {0, 100000};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  s_lanSock = sock;
  uint8_t announce[512];
  const size_t announceLen = buildLanPacket(announce, false);
  struct sockaddr_in mcastDest;
  memset(&mcastDest, 0, sizeof(mcastDest));
  mcastDest.sin_family = AF_INET;
  mcastDest.sin_port = htons(kLanPort);
  mcastDest.sin_addr.s_addr = inet_addr("224.0.0.251");

  for (int round = 0; round < 3 && shared::running.load(std::memory_order_acquire); ++round) {
    sendto(sock, announce, announceLen, 0, reinterpret_cast<struct sockaddr*>(&mcastDest), sizeof(mcastDest));
    vTaskDelay(pdMS_TO_TICKS(180));
  }

  uint8_t rx[512];
  uint8_t reply[512];
  while (shared::running.load(std::memory_order_acquire)) {
    struct sockaddr_in src;
    socklen_t srclen = sizeof(src);
    const int n = recvfrom(sock, rx, sizeof(rx), 0, reinterpret_cast<struct sockaddr*>(&src), &srclen);
    if (n < 12) continue;
    const uint16_t flags = static_cast<uint16_t>((rx[2] << 8) | rx[3]);
    const uint16_t qd = static_cast<uint16_t>((rx[4] << 8) | rx[5]);
    if ((flags & 0x8000u) || qd == 0) continue;
    bool found = false;
    for (int i = 0; i + static_cast<int>(sizeof(kServiceQNameLan)) <= n; ++i) {
      if (memcmp(rx + i, kServiceQNameLan, sizeof(kServiceQNameLan)) == 0) {
        found = true;
        break;
      }
    }
    if (!found) continue;
    memcpy(reply, announce, announceLen);  // rebuild unicast TTL=10 for cleanliness
    const size_t replyLen = buildLanPacket(reply, true);
    reply[0] = rx[0];
    reply[1] = rx[1];
    sendto(sock, reply, replyLen, 0, reinterpret_cast<struct sockaddr*>(&src), srclen);
  }
  close(sock);
  s_lanSock = -1;
}

// ---------------------------------------------------------------------------
// Media metadata events (OPack subset + JSON field extraction, no DOM alloc)
// ---------------------------------------------------------------------------

struct MediaEvent {
  char title[128] = {};
  char artist[128] = {};
  char album[128] = {};
  char coverUrl[640] = {};
  int64_t durationMs = -1;
  int64_t positionMs = -1;
  int wireState = -1;  // 0 stopped, 2 playing, 3 paused
  bool hasTitle = false, hasArtist = false, hasAlbum = false, hasCoverUrl = false;
  bool hasDuration = false, hasPosition = false, hasState = false;
};

int wireToPlayerState(int wire) {
  if (wire == 2) return 2;
  if (wire == 3) return 3;
  if (wire == 0) return 0;
  return -1;
}

bool nameIs(const char* name, const char* a, const char* b, const char* c = nullptr) {
  if (!name) return false;
  return (a && strcmp(name, a) == 0) || (b && strcmp(name, b) == 0) || (c && strcmp(name, c) == 0);
}

void applyMediaField(MediaEvent& ev, const char* name, bool isInt, uint64_t intVal, bool isStr, const char* strVal) {
  if (!name) return;
  if (nameIs(name, "mTitle", "title", "songName") && isStr && strVal && strVal[0]) {
    snprintf(ev.title, sizeof(ev.title), "%s", strVal);
    ev.hasTitle = true;
  } else if (nameIs(name, "mArtist", "artist", "singer") && isStr && strVal && strVal[0]) {
    snprintf(ev.artist, sizeof(ev.artist), "%s", strVal);
    ev.hasArtist = true;
  } else if (nameIs(name, "mAlbum", "album", nullptr) && isStr && strVal && strVal[0]) {
    snprintf(ev.album, sizeof(ev.album), "%s", strVal);
    ev.hasAlbum = true;
  } else if ((nameIs(name, "mCoverUrl", "coverUrl", "cover") || nameIs(name, "mArt", "artwork", "artworkUrl") ||
              nameIs(name, "albumArt", "albumArtURI", "albumArtUrl") || nameIs(name, "cover_url", "art", nullptr)) &&
             isStr && strVal && strncmp(strVal, "http", 4) == 0) {
    snprintf(ev.coverUrl, sizeof(ev.coverUrl), "%s", strVal);
    ev.hasCoverUrl = true;
  } else if ((nameIs(name, "mDuration", "duration", "durationMs") || strcmp(name, "duration_ms") == 0) &&
             (isInt || isStr)) {
    ev.durationMs = isStr ? strtoll(strVal, nullptr, 10) : static_cast<int64_t>(intVal);
    ev.hasDuration = true;
  } else if ((nameIs(name, "mPosition", "position", "positionMs") || strcmp(name, "position_ms") == 0) &&
             (isInt || isStr)) {
    ev.positionMs = isStr ? strtoll(strVal, nullptr, 10) : static_cast<int64_t>(intVal);
    ev.hasPosition = true;
  } else if ((nameIs(name, "mDeviceState", "deviceState", "state") ||
              nameIs(name, "setState", "mediaState", "playState") || nameIs(name, "status", "playStatus", nullptr)) &&
             (isInt || isStr)) {
    int ws = isInt ? static_cast<int>(intVal) : atoi(strVal ? strVal : "0");
    if (isStr && strVal && (strcasecmp(strVal, "playing") == 0 || strcasecmp(strVal, "play") == 0))
      ws = 2;
    else if (isStr && strVal && (strcasecmp(strVal, "paused") == 0 || strcasecmp(strVal, "pause") == 0))
      ws = 3;
    else if (isStr && strVal && (strcasecmp(strVal, "stopped") == 0 || strcasecmp(strVal, "stop") == 0))
      ws = 0;
    if (wireToPlayerState(ws) >= 0) {
      ev.wireState = ws;
      ev.hasState = true;
    }
  }
}

bool opackReadLabel(const uint8_t* data, size_t len, size_t& off, char* label, size_t labelCap) {
  if (off >= len) return false;
  const size_t ll = data[off++];
  if (ll == 0 || ll > len - off) return false;
  const size_t copy = (ll < labelCap - 1) ? ll : (labelCap - 1);
  memcpy(label, data + off, copy);
  label[copy] = '\0';
  off += ll;
  return true;
}

bool opackReadValue(const uint8_t* data, size_t len, size_t& off, uint8_t& type, uint64_t& intVal, bool& isInt,
                    char* str, size_t strCap, bool& isStr) {
  if (off >= len) return false;
  type = data[off++];
  intVal = 0;
  isInt = false;
  isStr = false;
  if (str && strCap > 0) str[0] = '\0';

  if (type == 0x03) {
    if (off >= len) return false;
    intVal = data[off++];
    isInt = true;
    return true;
  }
  if (type == 0x06 || type == 0x07) {
    if (len - off < 4) return false;
    intVal = be32(data + off);
    off += 4;
    isInt = true;
    return true;
  }
  if (type == 0x09) {
    if (len - off < 8) return false;
    intVal = be64(data + off);
    off += 8;
    isInt = true;
    return true;
  }
  if (type == 0x14) {
    if (len - off < 4) return false;
    const uint32_t vl = be32(data + off);
    off += 4;
    if (vl > len - off) return false;
    if (str && strCap > 0) {
      const size_t copy = vl < strCap - 1 ? vl : strCap - 1;
      memcpy(str, data + off, copy);
      str[copy] = '\0';
    }
    off += vl;
    isStr = true;
    return true;
  }
  if (type == 0x16) {
    if (len - off < 4) return false;
    const uint32_t ol = be32(data + off);
    off += 4;
    if (ol > len - off) return false;
    off += ol;  // nested object skipped by generic walker
    return true;
  }
  return false;
}

bool parseMediaInfoEx(const uint8_t* payload, size_t plen, MediaEvent& ev) {
  size_t off = 0;
  char root[32];
  if (!opackReadLabel(payload, plen, off, root, sizeof(root)) || strcmp(root, "mediaInfoEx") != 0) return false;
  if (plen - off < 5 || payload[off++] != 0x16) return false;
  const uint32_t objLen = be32(payload + off);
  off += 4;
  if (objLen > plen - off) return false;
  const size_t end = off + objLen;
  bool any = false;
  char name[64];
  char strBuf[640];
  while (off < end) {
    uint8_t type = 0;
    uint64_t iv = 0;
    bool isInt = false, isStr = false;
    if (!opackReadLabel(payload, end, off, name, sizeof(name)) ||
        !opackReadValue(payload, end, off, type, iv, isInt, strBuf, sizeof(strBuf), isStr)) {
      return false;
    }
    applyMediaField(ev, name, isInt, iv, isStr, strBuf);
    if (ev.hasTitle || ev.hasArtist || ev.hasAlbum || ev.hasCoverUrl || ev.hasState || ev.hasDuration || ev.hasPosition)
      any = true;
  }
  return any;
}

bool parseNotifyPayload(const uint8_t* payload, size_t plen, MediaEvent& ev) {
  if (!payload || plen == 0) return false;
  if (parseMediaInfoEx(payload, plen, ev)) return true;

  size_t off = 0;
  char root[64];
  if (!opackReadLabel(payload, plen, off, root, sizeof(root))) return false;
  uint8_t type = 0;
  uint64_t iv = 0;
  bool isInt = false, isStr = false;
  char strBuf[640];
  if (!opackReadValue(payload, plen, off, type, iv, isInt, strBuf, sizeof(strBuf), isStr)) return false;
  const bool rootRecognized = (wireToPlayerState(0) >= 0);  // always apply field below
  (void)rootRecognized;
  applyMediaField(ev, root, isInt, iv, isStr, strBuf);
  bool any =
      ev.hasTitle || ev.hasArtist || ev.hasAlbum || ev.hasCoverUrl || ev.hasState || ev.hasDuration || ev.hasPosition;

  while (off < plen) {
    char name[64];
    if (!opackReadLabel(payload, plen, off, name, sizeof(name)) ||
        !opackReadValue(payload, plen, off, type, iv, isInt, strBuf, sizeof(strBuf), isStr)) {
      break;
    }
    applyMediaField(ev, name, isInt, iv, isStr, strBuf);
  }
  any = ev.hasTitle || ev.hasArtist || ev.hasAlbum || ev.hasCoverUrl || ev.hasState || ev.hasDuration || ev.hasPosition;
  return any;
}

// Lightweight JSON key scanner (handles \uXXXX surrogate pairs, skips huge values safely).
const char* jsonFindValue(const char* json, const char* keyWithQuotes) {
  const size_t keyLen = strlen(keyWithQuotes);
  const char* p = json;
  while ((p = strstr(p, keyWithQuotes)) != nullptr) {
    const bool atKey = (p == json || strchr("{, \t\r\n", p[-1]) != nullptr);
    const char* after = p + keyLen;
    while (*after == ' ' || *after == '\t' || *after == '\r' || *after == '\n') ++after;
    if (atKey && *after == ':') {
      ++after;
      while (*after == ' ' || *after == '\t' || *after == '\r' || *after == '\n') ++after;
      return after;
    }
    ++p;
  }
  return nullptr;
}

int hexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

size_t appendCodepoint(char* out, size_t outCap, size_t n, uint32_t cp) {
  uint8_t bytes[4];
  size_t count = 0;
  if (cp < 0x80) {
    bytes[0] = static_cast<uint8_t>(cp);
    count = 1;
  } else if (cp < 0x800) {
    bytes[0] = static_cast<uint8_t>(0xC0 | (cp >> 6));
    bytes[1] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
    count = 2;
  } else if (cp < 0x10000) {
    bytes[0] = static_cast<uint8_t>(0xE0 | (cp >> 12));
    bytes[1] = static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F));
    bytes[2] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
    count = 3;
  } else if (cp <= 0x10FFFF) {
    bytes[0] = static_cast<uint8_t>(0xF0 | (cp >> 18));
    bytes[1] = static_cast<uint8_t>(0x80 | ((cp >> 12) & 0x3F));
    bytes[2] = static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F));
    bytes[3] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
    count = 4;
  }
  if (count == 0 || n + count >= outCap) return n;  // truncate cleanly instead of failing
  memcpy(out + n, bytes, count);
  return n + count;
}

bool jsonCopyString(const char* json, const char* keyQuoted, char* out, size_t outCap) {
  if (!outCap) return false;
  const char* p = jsonFindValue(json, keyQuoted);
  if (!p || *p != '"') return false;
  ++p;
  size_t n = 0;
  while (*p) {
    if (*p == '"') {
      out[n] = '\0';
      return true;
    }
    if (*p != '\\') {
      if (n + 1 < outCap) out[n] = *p;
      ++n;
      if (n >= outCap) n = outCap - 1;
      ++p;
      continue;
    }
    ++p;
    if (!*p) return false;
    switch (*p) {
      case '"':
      case '\\':
      case '/':
        if (n + 1 < outCap) out[n++] = *p;
        break;
      case 'b':
        if (n + 1 < outCap) out[n++] = '\b';
        break;
      case 'f':
        if (n + 1 < outCap) out[n++] = '\f';
        break;
      case 'n':
        if (n + 1 < outCap) out[n++] = '\n';
        break;
      case 'r':
        if (n + 1 < outCap) out[n++] = '\r';
        break;
      case 't':
        if (n + 1 < outCap) out[n++] = '\t';
        break;
      case 'u': {
        uint32_t cp = 0;
        for (int i = 1; i <= 4; ++i) {
          const int d = hexDigit(p[i]);
          if (d < 0) return false;
          cp = (cp << 4) | static_cast<uint32_t>(d);
        }
        p += 4;
        if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
          uint32_t low = 0;
          bool ok = true;
          for (int i = 2; i < 6; ++i) {
            const int d = hexDigit(p[i]);
            if (d < 0) ok = false;
            low = (low << 4) | static_cast<uint32_t>(d < 0 ? 0 : d);
          }
          if (!ok || low < 0xDC00 || low > 0xDFFF) return false;
          cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
          p += 6;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
          return false;
        }
        n = appendCodepoint(out, outCap, n, cp);
        continue;
      }
      default:
        return false;
    }
    ++p;
  }
  return false;
}

bool jsonCopyAliases(const char* json, const char* const* keys, char* out, size_t outCap) {
  for (size_t i = 0; keys[i]; ++i) {
    char tmp[256];
    if (!jsonCopyString(json, keys[i], tmp, sizeof(tmp))) continue;
    char* start = tmp;
    while (*start && isspace(static_cast<uint8_t>(*start))) ++start;
    char* end = start + strlen(start);
    while (end > start && isspace(static_cast<uint8_t>(end[-1]))) --end;
    if (end == start) continue;
    size_t len = static_cast<size_t>(end - start);
    if (len >= outCap) len = outCap - 1;
    memmove(out, start, len);
    out[len] = '\0';
    return true;
  }
  return false;
}

bool jsonReadNumber(const char* json, const char* keyQuoted, int64_t& out) {
  const char* p = jsonFindValue(json, keyQuoted);
  if (!p) return false;
  const bool quoted = (*p == '"');
  if (quoted) ++p;
  char* end = nullptr;
  const long long v = strtoll(p, &end, 10);
  if (end == p) return false;
  if (quoted && *end != '"') return false;
  out = v;
  return true;
}

bool jsonStateValue(const char* json, const char* const* keys, int64_t& out) {
  for (size_t i = 0; keys[i]; ++i) {
    if (jsonReadNumber(json, keys[i], out)) return true;
  }
  char st[32];
  for (size_t i = 0; keys[i]; ++i) {
    if (!jsonCopyString(json, keys[i], st, sizeof(st))) continue;
    if (strcasecmp(st, "playing") == 0 || strcasecmp(st, "play") == 0) {
      out = 2;
      return true;
    }
    if (strcasecmp(st, "paused") == 0 || strcasecmp(st, "pause") == 0) {
      out = 3;
      return true;
    }
    if (strcasecmp(st, "stopped") == 0 || strcasecmp(st, "stop") == 0) {
      out = 0;
      return true;
    }
  }
  return false;
}

bool parseSetMediaInfoJson(const uint8_t* payload, size_t plen, MediaEvent& ev, unsigned depth = 0) {
  if (!payload || plen == 0 || plen > kMaxPayload) return false;
  char* json = static_cast<char*>(psramAlloc(plen + 1));
  if (!json) return false;
  memcpy(json, payload, plen);
  json[plen] = '\0';

  static const char* const titleKeys[] = {"\"mTitle\"", "\"title\"", "\"songName\"", "\"mSongName\"", nullptr};
  static const char* const artistKeys[] = {"\"mArtist\"", "\"artist\"", "\"singer\"", "\"artistName\"", nullptr};
  static const char* const albumKeys[] = {"\"mAlbum\"", "\"album\"", nullptr};
  static const char* const coverKeys[] = {"\"mCoverUrl\"",   "\"coverUrl\"",   "\"cover\"",    "\"mArt\"",
                                          "\"artwork\"",     "\"artworkUrl\"", "\"albumArt\"", "\"albumArtURI\"",
                                          "\"albumArtUrl\"", "\"cover_url\"",  "\"art\"",      nullptr};
  static const char* const durKeys[] = {"\"mDuration\"", "\"duration\"", "\"durationMs\"", "\"duration_ms\"", nullptr};
  static const char* const posKeys[] = {"\"mPosition\"", "\"position\"", "\"positionMs\"", "\"position_ms\"", nullptr};
  static const char* const devStateKeys[] = {"\"mDeviceState\"", "\"deviceState\"", "\"setState\"", "\"mediaState\"",
                                             "\"playState\"",    "\"state\"",       nullptr};

  bool ok = false;
  char* v = static_cast<char*>(malloc(640));
  if (v) {
    if (jsonCopyAliases(json, titleKeys, v, 640) && v[0]) {
      snprintf(ev.title, sizeof(ev.title), "%s", v);
      ev.hasTitle = true;
      ok = true;
    }
    if (jsonCopyAliases(json, artistKeys, v, 640) && v[0]) {
      snprintf(ev.artist, sizeof(ev.artist), "%s", v);
      ev.hasArtist = true;
      ok = true;
    }
    if (jsonCopyAliases(json, albumKeys, v, 640) && v[0]) {
      snprintf(ev.album, sizeof(ev.album), "%s", v);
      ev.hasAlbum = true;
      ok = true;
    }
    if (jsonCopyAliases(json, coverKeys, v, 640) && strncmp(v, "http", 4) == 0) {
      snprintf(ev.coverUrl, sizeof(ev.coverUrl), "%s", v);
      ev.hasCoverUrl = true;
      ok = true;
    }
    free(v);
  }
  int64_t num = 0;
  for (size_t i = 0; durKeys[i]; ++i) {
    if (jsonReadNumber(json, durKeys[i], num)) {
      ev.durationMs = num;
      ev.hasDuration = true;
      ok = true;
      break;
    }
  }
  for (size_t i = 0; posKeys[i]; ++i) {
    if (jsonReadNumber(json, posKeys[i], num)) {
      ev.positionMs = num;
      ev.hasPosition = true;
      ok = true;
      break;
    }
  }
  if (jsonStateValue(json, devStateKeys, num) && wireToPlayerState(static_cast<int>(num)) >= 0) {
    ev.wireState = static_cast<int>(num);
    ev.hasState = true;
    ok = true;
  }

  if (depth == 0) {
    static const char* const nestedKeys[] = {"\"mediaInfo\"", "\"mediaInfoEx\"", "\"metadata\"", nullptr};
    char* nested = static_cast<char*>(psramAlloc(plen + 1));
    if (nested) {
      for (size_t i = 0; nestedKeys[i]; ++i) {
        if (!jsonCopyString(json, nestedKeys[i], nested, plen + 1)) continue;
        if (nested[0] != '{' && nested[0] != '[') continue;
        MediaEvent sub;
        if (parseSetMediaInfoJson(reinterpret_cast<const uint8_t*>(nested), strlen(nested), sub, depth + 1)) {
          if (sub.hasTitle && !ev.hasTitle) {
            memcpy(ev.title, sub.title, sizeof(ev.title));
            ev.hasTitle = true;
          }
          if (sub.hasArtist && !ev.hasArtist) {
            memcpy(ev.artist, sub.artist, sizeof(ev.artist));
            ev.hasArtist = true;
          }
          if (sub.hasAlbum && !ev.hasAlbum) {
            memcpy(ev.album, sub.album, sizeof(ev.album));
            ev.hasAlbum = true;
          }
          if (sub.hasCoverUrl && !ev.hasCoverUrl) {
            snprintf(ev.coverUrl, sizeof(ev.coverUrl), "%s", sub.coverUrl);
            ev.hasCoverUrl = true;
          }
          if (sub.hasDuration && !ev.hasDuration) {
            ev.durationMs = sub.durationMs;
            ev.hasDuration = true;
          }
          if (sub.hasPosition && !ev.hasPosition) {
            ev.positionMs = sub.positionMs;
            ev.hasPosition = true;
          }
          if (sub.hasState && !ev.hasState) {
            ev.wireState = sub.wireState;
            ev.hasState = true;
          }
          ok = true;
          break;
        }
      }
      free(nested);
    }
  }
  free(json);
  return ok;
}

bool parseMediaStatePayload(const uint8_t* payload, size_t plen, MediaEvent& ev) {
  if (!payload || plen == 0) return false;
  MediaEvent tmp;
  if (parseNotifyPayload(payload, plen, tmp)) {
    ev = tmp;
    return true;
  }
  if (parseSetMediaInfoJson(payload, plen, tmp)) {
    ev = tmp;
    return true;
  }
  if (plen == 4) {
    const int ws = static_cast<int>(be32(payload));
    if (wireToPlayerState(ws) >= 0) {
      ev.wireState = ws;
      ev.hasState = true;
      return true;
    }
  }
  if (plen == 5 && payload[0] == 0) {
    const int ws = static_cast<int>(be32(payload + 1));
    if (wireToPlayerState(ws) >= 0) {
      ev.wireState = ws;
      ev.hasState = true;
      return true;
    }
  }
  return false;
}

// Apply parsed metadata to shared snapshot + local audio pause state.
// ignoreStubStopped: SetMediaInfo with a song title and STOPPED is a track-change stub.
void applyMediaEvent(MediaEvent& ev, bool allowPlaybackStateChange, bool ignoreStubStopped) {
  if (ignoreStubStopped && ev.hasTitle && ev.hasState && ev.wireState == 0) {
    ev.hasState = false;
  }
  bool stateChanged = false;
  PlayState newState = PlayState::Stopped;
  lockState();
  if (ev.hasTitle && ev.title[0] && strcmp(snap.title, ev.title) != 0) {
    // New track: drop the previous song's cover until its cover URL arrives.
    snap.coverUrl[0] = '\0';
    snap.coverRev++;
  }
  if (ev.hasTitle && ev.title[0]) snprintf(snap.title, sizeof(snap.title), "%s", ev.title);
  if (ev.hasArtist && ev.artist[0]) snprintf(snap.artist, sizeof(snap.artist), "%s", ev.artist);
  if (ev.hasAlbum && ev.album[0]) snprintf(snap.album, sizeof(snap.album), "%s", ev.album);
  if (ev.hasCoverUrl && ev.coverUrl[0] && strcmp(snap.coverUrl, ev.coverUrl) != 0) {
    snprintf(snap.coverUrl, sizeof(snap.coverUrl), "%s", ev.coverUrl);
    snap.coverRev++;
  }
  if (ev.hasDuration && ev.durationMs > 0)
    snap.durationMs = ev.durationMs > 0xFFFFFFFFLL ? 0xFFFFFFFFu : static_cast<uint32_t>(ev.durationMs);
  if (ev.hasPosition && ev.positionMs >= 0) snap.positionMs = static_cast<uint64_t>(ev.positionMs);
  if (ev.hasState && allowPlaybackStateChange) {
    if (ev.wireState == 2) {
      newState = PlayState::Playing;
      stateChanged = true;
    } else if (ev.wireState == 3) {
      newState = PlayState::Paused;
      stateChanged = true;
    } else if (ev.wireState == 0) {
      newState = PlayState::Stopped;
      stateChanged = true;
    }
  }
  unlockState();

  if (stateChanged) {
    setPlayState(newState);
    s_posHintLastMs = -1;
  }
}

void projectStateFromPosition(int64_t& posMs, bool& hasState, int& wireState) {
  const uint32_t gen = s_mediaGen.load();
  lockState();
  const uint32_t curGen = s_posHintGen;
  if (curGen != gen) {
    s_posHintLastMs = -1;
    s_posHintLastRxUs = 0;
    s_posHintGen = gen;
    s_posHintStalledTicks = 0;
  }
  const int64_t nowUs = esp_timer_get_time();
  int inferred = -1;  // -1 unknown, 2 playing, 3 paused
  if (s_posHintLastMs >= 0 && s_posHintLastRxUs > 0) {
    const int64_t delta = posMs - s_posHintLastMs;
    const int64_t absDelta = delta < 0 ? -delta : delta;
    const int64_t elapsedMs = (nowUs - s_posHintLastRxUs) / 1000LL;
    if (elapsedMs >= 250 && delta >= 250 && delta <= elapsedMs + 1500) {
      inferred = 2;
      s_posHintStalledTicks = 0;
    } else if (absDelta <= 150 && (nowUs - s_posHintLastRxUs) >= 500000LL) {
      if (s_posHintStalledTicks < 255) ++s_posHintStalledTicks;
      inferred = 3;
    } else {
      s_posHintStalledTicks = 0;
    }
  }
  s_posHintLastMs = posMs;
  s_posHintLastRxUs = nowUs;
  const PlayState curState = snap.state;
  unlockState();

  const int curWire = (curState == PlayState::Playing) ? 2 : (curState == PlayState::Paused ? 3 : 0);
  if (inferred >= 0 && inferred != curWire) {
    wireState = inferred;
    hasState = true;
  }
}

// Build the 9-byte + body empty mediaInfoEx OPack (mTitle: "") used for skip/reverse registration.
int buildEmptyMediaInfoEx(uint8_t* data, size_t cap) {
  if (cap < 48) return -1;
  size_t off = 0;
  auto writeLabel = [&](const char* s) {
    const size_t l = strlen(s);
    data[off++] = static_cast<uint8_t>(l);
    memcpy(data + off, s, l);
    off += l;
  };
  writeLabel("mediaInfoEx");
  data[off++] = 0x16;
  const size_t lenPos = off;
  off += 4;
  const size_t objStart = off;
  writeLabel("mTitle");
  data[off++] = 0x14;
  data[off++] = 0;
  data[off++] = 0;
  data[off++] = 0;
  data[off++] = 0;
  const uint32_t objLen = static_cast<uint32_t>(off - objStart);
  data[lenPos] = static_cast<uint8_t>((objLen >> 24) & 0xFF);
  data[lenPos + 1] = static_cast<uint8_t>((objLen >> 16) & 0xFF);
  data[lenPos + 2] = static_cast<uint8_t>((objLen >> 8) & 0xFF);
  data[lenPos + 3] = static_cast<uint8_t>(objLen & 0xFF);
  return static_cast<int>(off);
}

void notifyEmptyMediaInfoEx(Session* sess, const char* reason) {
  uint8_t mi[64];
  const int len = buildEmptyMediaInfoEx(mi, sizeof(mi));
  if (len <= 0) return;
  const int ret = sendEncryptedAutoSeq(sess, kCmdNotify, mi, static_cast<uint32_t>(len));
  if (ret > 0) {
    sess->mediaInfoNotifySent = true;
    LOG_INF(TAG, "NOTIFY empty mediaInfoEx (%s) sent", reason ? reason : "");
  }
}

void sendCapabilityNotifies(Session* sess) {
  const uint8_t modeBody[] = {4, 'm', 'o', 'd', 'e', 3, 2};
  sendPlainCmd(sess, kCmdNotify, 5, modeBody, sizeof(modeBody));
  uint8_t mi[64];
  const int miLen = buildEmptyMediaInfoEx(mi, sizeof(mi));
  if (miLen > 0) sendPlainCmd(sess, kCmdNotify, 6, mi, static_cast<uint32_t>(miLen));
  const uint8_t stateBody[] = {5, 's', 't', 'a', 't', 'e', 3, 0};
  sendPlainCmd(sess, kCmdNotify, 7, stateBody, sizeof(stateBody));
}

int buildDeviceInfoPayload(uint8_t* out, size_t outMax) {
  struct Field {
    const char* key;
    const char* val;
  };
  char devId[16];
  snprintf(devId, sizeof(devId), "%s", s_deviceId);
  const Field fields[] = {
      {"alonePlayCapacity", "0"}, {"canAlonePlayCtrl", "1"}, {"canHeadsetCtrl", "0"},
      {"canRevCtrl", "1"},        {"channel", ""},           {"deviceId", devId},
      {"deviceType", kDevField},  {"model", "Android TV"},   {"needAblum", "1"},
      {"needLrc", "1"},           {"needPos", "1"},          {"romVersion", ""},
      {"support", "audio"},
  };
  uint8_t body[512];
  size_t b = 0;
  for (const auto& f : fields) {
    const size_t kl = strlen(f.key);
    const size_t vl = strlen(f.val);
    if (b + 1 + kl + 1 + 2 + vl > sizeof(body)) return -1;
    body[b++] = static_cast<uint8_t>(kl);
    memcpy(body + b, f.key, kl);
    b += kl;
    body[b++] = 0x0C;
    body[b++] = static_cast<uint8_t>((vl >> 8) & 0xFF);
    body[b++] = static_cast<uint8_t>(vl & 0xFF);
    memcpy(body + b, f.val, vl);
    b += vl;
  }
  if (3 + b > outMax) return -1;
  out[0] = 0x00;
  out[1] = 0x01;
  out[2] = 0x55;
  memcpy(out + 3, body, b);
  return static_cast<int>(3 + b);
}

// ---------------------------------------------------------------------------
// Session key derivation + session frame dispatch
// ---------------------------------------------------------------------------

void deriveSessionKey(uint32_t peerIpRaw, uint16_t peerPort, uint32_t localIpRaw, uint16_t localPort, Session* sess) {
  char buf[64];
  uint8_t lip[4], pip[4];
  ipv4Octets(localIpRaw, lip);
  ipv4Octets(peerIpRaw, pip);
  int off = snprintf(buf, sizeof(buf), "%u.%u.%u.%u%u", lip[0], lip[1], lip[2], lip[3], localPort);
  off += snprintf(buf + off, sizeof(buf) - off, "%u.%u.%u.%u%u", pip[0], pip[1], pip[2], pip[3], peerPort);
  for (int i = 0; i < off; ++i) {
    if (buf[i] >= '0' && buf[i] <= '9') buf[i] = static_cast<char>('a' + (buf[i] - '0'));
  }
  char authKey[33];
  md5Hex(buf, static_cast<size_t>(off), authKey);
  memcpy(sess->aesKey, authKey, 16);
  memcpy(sess->encIv, authKey, 16);
  memcpy(sess->decIv, authKey, 16);
  memcpy(sess->authKey, authKey, 32);
  sess->authKey[32] = '\0';
  sess->hasSessionKey = true;
}

void generateAuthMsg(Session* sess) {
  uint8_t rb[16];
  for (int i = 0; i < 16; i += 4) {
    const uint32_t r = esp_random();
    memcpy(rb + i, &r, 4);
  }
  hexLower(rb, 16, sess->authMsg);
}

bool jsonExtract16AfterKey(const char* json, const char* keyName, uint8_t out16[16]) {
  const char* p = strstr(json, keyName);
  if (!p) return false;
  p = strchr(p, ':');
  if (!p) return false;
  ++p;
  while (*p == ' ' || *p == '\t' || *p == '"') ++p;
  if (strlen(p) < 16) return false;
  memcpy(out16, p, 16);
  return true;
}

bool startRtspSession(const char* host, int port, bool force);  // defined in RTSP section below
void tryRestartRtsp(const char* reason);

void refreshConnectedFlagsLocked() {
  // Called with s_sendMutex held: publish whether any session is authenticated.
  int authCount = 0;
  Session* best = nullptr;
  for (auto& s : s_sessions) {
    if (s.inUse && s.authenticated) {
      ++authCount;
      if (!best) best = &s;
    }
  }
  if (s_activeSession && s_activeSession->inUse && s_activeSession->authenticated)
    best = s_activeSession;
  else
    s_activeSession = best;

  lockState();
  snap.connected = (authCount > 0);
  snap.authenticated = (authCount > 0);
  unlockState();
}

bool handleSessionFrame(Session* sess, uint16_t cmd, uint16_t seq, uint8_t outerType, const uint8_t* origPayload,
                        uint32_t origPlen, const uint8_t* decBuf, int decLen, bool wasEncrypted, bool& closeConn) {
  const uint8_t* payload = origPayload;
  uint32_t plen = origPlen;
  if (wasEncrypted && decBuf && decLen >= 0) {
    payload = decBuf;
    plen = static_cast<uint32_t>(decLen);
  }

  // AloneMediaPlayer namespace (outer=0x04)
  if (outerType == 0x04) {
    const uint8_t sub = static_cast<uint8_t>(cmd & 0xFF);
    if (sub == 0x14) {
      MediaEvent ev;
      if (parseMediaStatePayload(payload, plen, ev)) applyMediaEvent(ev, true, false);
      sendEncryptedCmd(sess, static_cast<uint16_t>(cmd + 1), seq, nullptr, 0);
    } else if (sub == 0x16) {
      lockState();
      const uint32_t wire = (snap.state == PlayState::Playing) ? 2 : (snap.state == PlayState::Paused ? 3 : 0);
      unlockState();
      const uint8_t st[] = {0, static_cast<uint8_t>(wire >> 24), static_cast<uint8_t>(wire >> 16),
                            static_cast<uint8_t>(wire >> 8), static_cast<uint8_t>(wire)};
      sendEncryptedCmd(sess, static_cast<uint16_t>(cmd + 1), seq, st, sizeof(st));
    } else if (sub == 0x18) {
      MediaEvent ev;
      bool parsed = parseSetMediaInfoJson(payload, plen, ev);
      if (!parsed) parsed = parseNotifyPayload(payload, plen, ev);
      if (parsed) applyMediaEvent(ev, true, false);
      sendEncryptedCmd(sess, static_cast<uint16_t>(cmd + 1), seq, nullptr, 0);
    }
    return true;
  }

  if (cmd == kCmdNotify) {
    MediaEvent ev;
    if (parseNotifyPayload(payload, plen, ev)) applyMediaEvent(ev, true, false);
    return true;  // NOTIFY is fire-and-forget, never ACK
  }

  switch (cmd) {
    case kCmdNativeVersion: {
      uint8_t verBuf[16];
      const int vlen = snprintf(reinterpret_cast<char*>(verBuf), sizeof(verBuf), "%s", kReceiverVersion) + 1;
      sendPlainCmd(sess, kCmdNativeVersionAck, seq, verBuf, static_cast<uint32_t>(vlen));
      break;
    }

    case kCmdSafetyAck:
      // Capability NOTIFY 5/6/7 must precede SafetyInfo
      sendCapabilityNotifies(sess);
      break;

    case kCmdOpenDevice: {
      if (wasEncrypted && plen > 0) {
        const char* wfd = static_cast<const char*>(memmem(payload, plen, "wfd://", 6));
        if (wfd) {
          char url[160];
          const size_t avail = plen - static_cast<size_t>(wfd - reinterpret_cast<const char*>(payload));
          const size_t ulen = avail < sizeof(url) - 1 ? avail : sizeof(url) - 1;
          memcpy(url, wfd, ulen);
          url[ulen] = '\0';

          char host[64] = {};
          int port = 8554;
          const char* u = strstr(url, "wfd://");
          if (u) {
            u += 6;
            const char* colon = strchr(u, ':');
            const char* q = strchr(u, '?');
            const char* endHost = colon ? colon : q;
            if (!endHost) endHost = u + strlen(u);
            const size_t hl = static_cast<size_t>(endHost - u);
            if (hl > 0 && hl < sizeof(host)) memcpy(host, u, hl);
            if (colon && (!q || colon < q)) port = atoi(colon + 1);
          }

          const uint8_t ackBody[] = {0, 0, 0, 0, 0};
          sendEncryptedCmd(sess, kCmdOpenDevice + 1, seq, ackBody, sizeof(ackBody));
          sess->mediaOpened = true;
          if (xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(1000))) {
            s_activeSession = sess;
            xSemaphoreGive(s_sendMutex);
          }
          if (!sess->mediaInfoNotifySent) notifyEmptyMediaInfoEx(sess, "OPEN fallback");
          if (host[0] && port > 0) startRtspSession(host, port, true);
        } else {
          LOG_INF(TAG, "OPEN without wfd:// url");
        }
      }
      break;
    }

    case kCmdHeartbeat:
      if (sess->hasSessionKey)
        sendEncryptedCmd(sess, kCmdHeartbeatAck, seq, nullptr, 0);
      else
        sendPlainCmd(sess, kCmdHeartbeatAck, seq, nullptr, 0);
      break;

    default: {
      if (cmd == kCmdSafetyInfo && outerType == 0x14) {
        static const char selectionJson[] =
            "{\n\t\"aesIvType\": \"2\",\n\t\"aesKeyType\": \"1\",\n\t\"authAlgorithmType\": \"4\",\n"
            "\t\"authKeyType\": \"1\",\n\t\"integrityType\": \"1\",\n\t\"result\": \"0\" \n} \n";
        sendPlainEnvelope(sess, kCmdSafetyInfoAck, seq, reinterpret_cast<const uint8_t*>(selectionJson),
                          strlen(selectionJson));
        if (!sess->challengeSent) {
          char cj[128];
          const int cjLen = snprintf(cj, sizeof(cj), "{\n\t\"authMsg\": \"%s\" \n} \n", sess->authMsg);
          if (sendEncryptedEnvelope(sess, kCmdSafetyAuth, 0, false, reinterpret_cast<const uint8_t*>(cj), cjLen) > 0) {
            sess->challengeSent = true;
          }
        }
        break;
      }

      if (cmd == kCmdSafetyInfoAck && outerType == 0x14) break;

      if (cmd == kCmdSafetyAuth && outerType == 0x14) {
        if (!decBuf || decLen <= 0) break;
        char peerAuthMsg[33] = {};
        const char* am = static_cast<const char*>(memmem(decBuf, decLen, "\"authMsg\"", 9));
        if (am) {
          am += 9;
          while (*am == ':' || *am == ' ' || *am == '\t') ++am;
          if (*am == '"') {
            ++am;
            const char* end =
                static_cast<const char*>(memchr(am, '"', (decBuf + decLen) - reinterpret_cast<const uint8_t*>(am)));
            if (end && end - am > 0 && end - am <= 32) {
              memcpy(peerAuthMsg, am, static_cast<size_t>(end - am));
            }
          }
        }
        if (peerAuthMsg[0]) {
          uint8_t hash[32];
          hmacSha256(reinterpret_cast<const uint8_t*>(sess->authKey), 32, reinterpret_cast<const uint8_t*>(peerAuthMsg),
                     strlen(peerAuthMsg), hash);
          hexLower(hash, 32, sess->pendingAckHex);
          sess->pendingAckSeq = seq;
          sess->pendingAckValid = true;
        }
        break;
      }

      if (cmd == kCmdSafetyAuthAck && outerType == 0x14) {
        if (!decBuf || decLen < 10) break;
        const uint8_t tagLen = decBuf[0];
        if (tagLen != 3 || decLen < 6 + tagLen) break;
        const uint32_t jsonLen = decBuf[5 + tagLen];
        if (jsonLen > static_cast<uint32_t>(decLen - 6 - tagLen)) break;
        const uint8_t* jsonRaw = decBuf + 6 + tagLen;
        char jbuf[512];
        const size_t copyLen = jsonLen < sizeof(jbuf) - 1 ? jsonLen : sizeof(jbuf) - 1;
        memcpy(jbuf, jsonRaw, copyLen);
        jbuf[copyLen] = '\0';

        char peerAck[65] = {};
        const char* am2 = strstr(jbuf, "\"authMsgAck\"");
        if (am2) {
          am2 = strchr(am2, ':');
          if (am2) {
            ++am2;
            while (*am2 == ' ' || *am2 == '\t' || *am2 == '"') ++am2;
            const size_t n = strcspn(am2, "\"");
            if (n > 0 && n < sizeof(peerAck)) memcpy(peerAck, am2, n);
          }
        }

        uint8_t expectedHash[32];
        hmacSha256(reinterpret_cast<const uint8_t*>(sess->authKey), 32, reinterpret_cast<const uint8_t*>(sess->authMsg),
                   strlen(sess->authMsg), expectedHash);
        char expectedHex[65];
        hexLower(expectedHash, 32, expectedHex);

        if (strcmp(peerAck, expectedHex) != 0) {
          LOG_INF(TAG, "SafetyAuthAck HMAC mismatch -> drop connection");
          closeConn = true;
          return false;
        }

        // Verified mutual auth: send deferred 0x1403 ack for phone's challenge, then mark open.
        if (xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(1000))) {
          s_activeSession = sess;
          xSemaphoreGive(s_sendMutex);
        }
        if (sess->pendingAckValid) {
          char ackJson[160];
          const int ajLen = snprintf(ackJson, sizeof(ackJson),
                                     "{\n\t\"authMsgAck\": \"%s\",\n\t\"result\": \"0\" \n} \n", sess->pendingAckHex);
          sendEncryptedEnvelope(sess, kCmdSafetyAuthAck, sess->pendingAckSeq, true,
                                reinterpret_cast<const uint8_t*>(ackJson), static_cast<uint32_t>(ajLen));
          sess->pendingAckValid = false;
        }

        sess->authenticated = true;
        lockState();
        snap.connected = true;
        snap.authenticated = true;
        unlockState();
        if (!sess->mediaInfoNotifySent) notifyEmptyMediaInfoEx(sess, "SafetyAuth");
        LOG_INF(TAG, "MiPlay control session authenticated");
        break;
      }

      if (cmd == kCmdGetDeviceInfo) {
        uint8_t* devInfo = static_cast<uint8_t*>(psramAlloc(1024));
        if (devInfo) {
          const int diLen = buildDeviceInfoPayload(devInfo, 1024);
          if (diLen > 0) {
            if (sess->hasSessionKey)
              sendEncryptedCmd(sess, kCmdGetDeviceInfo + 1, seq, devInfo, diLen);
            else
              sendPlainCmd(sess, kCmdGetDeviceInfo + 1, seq, devInfo, diLen);
          }
          free(devInfo);
        }
        break;
      }

      if (cmd == kCmdSetLocalDevInfo) {
        if (plen > 0 && memmem(payload, plen, "\"canAlonePlayCtrl\"", 18) && memmem(payload, plen, "\"1\"", 3)) {
          sendCapabilityNotifies(sess);
        }
        if (sess->hasSessionKey)
          sendEncryptedCmd(sess, kCmdSetLocalDevInfo + 1, seq, nullptr, 0);
        else
          sendPlainCmd(sess, kCmdSetLocalDevInfo + 1, seq, nullptr, 0);
        break;
      }

      if (cmd == kCmdGetMirrorMode) {
        const uint8_t modeResp[] = {0x00, 0x00, 0x00, 0x00, 0x01};  // mode 1 = mobile audio streaming
        if (sess->hasSessionKey)
          sendEncryptedCmd(sess, kCmdGetMirrorMode + 1, seq, modeResp, sizeof(modeResp));
        else
          sendPlainCmd(sess, kCmdGetMirrorMode + 1, seq, modeResp, sizeof(modeResp));
        break;
      }

      if (cmd == kCmdGetVolume) {
        lockState();
        const uint32_t vol = snap.volume;
        unlockState();
        const uint8_t vb[] = {0, static_cast<uint8_t>(vol >> 24), static_cast<uint8_t>(vol >> 16),
                              static_cast<uint8_t>(vol >> 8), static_cast<uint8_t>(vol)};
        sendEncryptedCmd(sess, kCmdGetVolume + 1, seq, vb, sizeof(vb));
        break;
      }

      if (cmd == kCmdGetState) {
        lockState();
        const uint32_t ws = (snap.state == PlayState::Playing) ? 2 : (snap.state == PlayState::Paused ? 3 : 0);
        unlockState();
        const uint8_t st[] = {0, static_cast<uint8_t>(ws >> 24), static_cast<uint8_t>(ws >> 16),
                              static_cast<uint8_t>(ws >> 8), static_cast<uint8_t>(ws)};
        sendEncryptedCmd(sess, kCmdGetState + 1, seq, st, sizeof(st));
        break;
      }

      if (cmd == kCmdGetMediaInfoAck) {
        MediaEvent ev;
        bool parsed = parseMediaInfoEx(payload, plen, ev);
        if (!parsed) parsed = parseSetMediaInfoJson(payload, plen, ev);
        if (!parsed) parsed = parseNotifyPayload(payload, plen, ev);
        if (parsed) applyMediaEvent(ev, true, false);
        break;
      }

      if (cmd == kCmdGetMediaInfo && outerType == 0x00) {
        notifyEmptyMediaInfoEx(sess, "GetMediaInfo");
        break;
      }

      if (cmd == kCmdSetPlaySource) {
        MediaEvent ev;
        if (parseSetMediaInfoJson(payload, plen, ev)) applyMediaEvent(ev, false, false);
        if (sendEncryptedCmd(sess, kCmdSetPlaySource + 1, seq, nullptr, 0) > 0) {
          sess->mediaOpened = true;
        }
        break;
      }

      if (cmd == kCmdSetVolume) {
        if (plen >= 4) {
          const uint32_t vol = be32(payload);
          if (vol <= 100) {
            lockState();
            snap.volume = vol;
            unlockState();
          }
        }
        lockState();
        const uint32_t vol = snap.volume;
        unlockState();
        const uint8_t ack[5] = {0, static_cast<uint8_t>(vol >> 24), static_cast<uint8_t>(vol >> 16),
                                static_cast<uint8_t>(vol >> 8), static_cast<uint8_t>(vol)};
        sendEncryptedCmd(sess, kCmdSetVolume + 1, seq, ack, sizeof(ack));
        const uint8_t volNotify[] = {0x06,
                                     'v',
                                     'o',
                                     'l',
                                     'u',
                                     'm',
                                     'e',
                                     0x07,
                                     static_cast<uint8_t>((vol >> 24) & 0xFF),
                                     static_cast<uint8_t>((vol >> 16) & 0xFF),
                                     static_cast<uint8_t>((vol >> 8) & 0xFF),
                                     static_cast<uint8_t>(vol & 0xFF)};
        sendEncryptedAutoSeq(sess, kCmdNotify, volNotify, sizeof(volNotify));
        break;
      }

      if (cmd == kCmdPause || cmd == kCmdResume || cmd == kCmdSetPosition) {
        if (cmd == kCmdPause) {
          setPlayState(PlayState::Paused);
        } else if (cmd == kCmdResume) {
          setPlayState(PlayState::Playing);
          if (s_mediaRestartPending.load()) tryRestartRtsp("resume");
        } else if (plen >= 8) {
          int64_t pos = static_cast<int64_t>(be64(payload));
          if (pos < 0) pos = 0;
          lockState();
          snap.positionMs = static_cast<uint64_t>(pos);
          unlockState();
          MediaEvent dummy;
          int ws = 0;
          projectStateFromPosition(pos, dummy.hasState, ws);
          if (dummy.hasState) setPlayState(ws == 2 ? PlayState::Playing : PlayState::Paused);
        }
        sendEncryptedCmd(sess, static_cast<uint16_t>(cmd + 1), seq, nullptr, 0);
        break;
      }

      if (cmd == 0x006C) {  // SetMirrorKey
        char* jcopy = static_cast<char*>(malloc(plen < 4096 ? plen + 1 : 4097));
        if (jcopy) {
          const size_t n = (plen < 4096) ? plen : 4096;
          memcpy(jcopy, payload, n);
          jcopy[n] = '\0';
          uint8_t sk[16], siv[16];
          bool gotSk = jsonExtract16AfterKey(jcopy, "\"streamKey\"", sk);
          bool gotIv = jsonExtract16AfterKey(jcopy, "\"streamIV\"", siv);
          if (gotSk && gotIv) {
            portENTER_CRITICAL(&keySpin);
            memcpy(streamKey, sk, 16);
            memcpy(streamIv, siv, 16);
            hasStreamKey = true;
            portEXIT_CRITICAL(&keySpin);
            streamKeyGen.fetch_add(1);
          }
          uint8_t ak[16];
          if (jsonExtract16AfterKey(jcopy, "\"authKey\"", ak)) {
            portENTER_CRITICAL(&keySpin);
            memcpy(mirrorAuthKey, ak, 16);
            mirrorAuthKey[16] = '\0';
            hasMirrorAuthKey = true;
            portEXIT_CRITICAL(&keySpin);
          }
          free(jcopy);
        }
        const uint8_t mkAck[] = {0x00};
        sendEncryptedCmd(sess, 0x006D, seq, mkAck, sizeof(mkAck));
        break;
      }

      if (cmd == kCmdSetMediaInfo) {
        MediaEvent ev;
        if (parseSetMediaInfoJson(payload, plen, ev)) applyMediaEvent(ev, true, true);
        sendEncryptedCmd(sess, kCmdSetMediaInfoAck, seq, nullptr, 0);
        tryRestartRtsp("SetMediaInfo");
        break;
      }

      if (cmd == kCmdSetMediaState) {
        MediaEvent ev;
        if (parseMediaStatePayload(payload, plen, ev)) applyMediaEvent(ev, true, false);
        sendEncryptedCmd(sess, kCmdSetMediaState + 1, seq, nullptr, 0);
        break;
      }

      // Fallback for remaining Alone/control commands
      break;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Task spawning helper: s_tasksAlive pre-incremented BEFORE xTaskCreate, and
// decremented right before vTaskDelete by each task's entry wrapper.
// ---------------------------------------------------------------------------

void clientTaskEntry(void* arg);
void tcpListenerTaskEntry(void* arg);
void lanTaskEntry(void* arg);
void mdnsAnnounceTaskEntry(void* arg);

bool spawnTask(TaskFunction_t fn, const char* name, uint32_t stackBytes, void* arg, UBaseType_t prio, BaseType_t core) {
  s_tasksAlive.fetch_add(1, std::memory_order_acq_rel);
  TaskHandle_t handle = nullptr;
  const BaseType_t ok = xTaskCreatePinnedToCore(fn, name, stackBytes, arg, prio, &handle, core);
  if (ok != pdPASS) {
    s_tasksAlive.fetch_sub(1, std::memory_order_acq_rel);
    LOG_ERR(TAG, "Failed to create task %s", name);
    return false;
  }
  return true;
}

void taskDoneAndDelete() {
  s_tasksAlive.fetch_sub(1, std::memory_order_acq_rel);
  vTaskDelete(nullptr);
}

// Asynchronous reverse-control queue: keeps blocking TCP/encrypted sends off the
// UI main thread so prev/next/play-pause buttons react on screen immediately.
struct CtrlCommand {
  char action[12];
  uint64_t value;
};
QueueHandle_t s_ctrlQueue = nullptr;

void ctrlTaskBody() {
  while (shared::running.load(std::memory_order_acquire)) {
    CtrlCommand cmd{};
    if (xQueueReceive(s_ctrlQueue, &cmd, pdMS_TO_TICKS(200)) != pdTRUE) continue;
    // Coalesce consecutive queued volume updates so volume bursts never lag.
    if (strcmp(cmd.action, "volume") == 0) {
      CtrlCommand peek{};
      while (xQueuePeek(s_ctrlQueue, &peek, 0) == pdTRUE && strcmp(peek.action, "volume") == 0) {
        xQueueReceive(s_ctrlQueue, &cmd, 0);
      }
    }
    if (!shared::running.load(std::memory_order_acquire)) break;
    sendReceiverControl(cmd.action, cmd.value);
  }
}

void ctrlTaskEntry(void*) {
  ctrlTaskBody();
  taskDoneAndDelete();
}

void lanTaskEntry(void* arg) {
  (void)arg;
  lanTaskBody();
  taskDoneAndDelete();
}

void mdnsAnnounceTaskEntry(void* arg) {
  (void)arg;
  mdnsAnnounceTaskBody();
  taskDoneAndDelete();
}

// Non-blocking connect bounded by select() so stop() never hangs on connect().
int connectTcpTimeout(const char* host, int port, uint32_t timeoutMs) {
  if (!host || !host[0] || port <= 0 || port > 65535) return -1;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_aton(host, &addr.sin_addr) == 0) {
    IPAddress ip;
    if (WiFi.hostByName(host, ip) != 1) return -1;
    const uint32_t hostOrder = (static_cast<uint32_t>(ip[0]) << 24) | (static_cast<uint32_t>(ip[1]) << 16) |
                               (static_cast<uint32_t>(ip[2]) << 8) | static_cast<uint32_t>(ip[3]);
    addr.sin_addr.s_addr = htonl(hostOrder);
  }

  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (fd < 0) return -1;
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  const int origFlags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, origFlags | O_NONBLOCK);
  int rc = connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
  if (rc < 0 && errno != EINPROGRESS) {
    close(fd);
    return -1;
  }
  if (rc < 0) {
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval tv = {static_cast<long>(timeoutMs / 1000), static_cast<long>((timeoutMs % 1000) * 1000)};
    rc = select(fd + 1, nullptr, &wfds, nullptr, &tv);
    if (rc <= 0 || !FD_ISSET(fd, &wfds)) {
      close(fd);
      return -1;
    }
    int soErr = 0;
    socklen_t sl = sizeof(soErr);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &sl) < 0 || soErr != 0) {
      close(fd);
      return -1;
    }
  }
  fcntl(fd, F_SETFL, origFlags & ~O_NONBLOCK);
  return fd;
}

void tcpListenerTaskBody() {
  int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (sock < 0) {
    LOG_ERR(TAG, "Listener socket() failed errno=%d", errno);
    return;
  }
  int opt = 1;
  setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  struct sockaddr_in serverAddr;
  memset(&serverAddr, 0, sizeof(serverAddr));
  serverAddr.sin_family = AF_INET;
  serverAddr.sin_port = htons(kControlPort);
  serverAddr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(sock, reinterpret_cast<struct sockaddr*>(&serverAddr), sizeof(serverAddr)) < 0) {
    LOG_ERR(TAG, "TCP bind 8899 failed errno=%d", errno);
    close(sock);
    return;
  }
  if (listen(sock, 8) < 0) {
    LOG_ERR(TAG, "TCP listen failed errno=%d", errno);
    close(sock);
    return;
  }
  s_listenSock = sock;
  LOG_INF(TAG, "TCP 8899 listening for MiPlay");

  while (shared::running.load(std::memory_order_acquire)) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    struct timeval tv = {0, 500000};
    const int sr = select(sock + 1, &rfds, nullptr, nullptr, &tv);
    if (sr < 0) {
      if (!shared::running.load()) break;
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if (sr == 0 || !FD_ISSET(sock, &rfds)) continue;
    if (!shared::running.load()) break;

    struct sockaddr_in peerAddr;
    socklen_t plen = sizeof(peerAddr);
    const int clientSock = accept(sock, reinterpret_cast<struct sockaddr*>(&peerAddr), &plen);
    if (clientSock < 0) continue;

    int nodelay = 1;
    setsockopt(clientSock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    struct timeval sndTv = {5, 0};
    setsockopt(clientSock, SOL_SOCKET, SO_SNDTIMEO, &sndTv, sizeof(sndTv));

    Session* slot = nullptr;
    if (xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
      for (auto& s : s_sessions) {
        if (!s.inUse && s.rxBuf) {
          memset(s.aesKey, 0, sizeof(s.aesKey));
          memset(s.encIv, 0, sizeof(s.encIv));
          memset(s.decIv, 0, sizeof(s.decIv));
          memset(s.authKey, 0, sizeof(s.authKey));
          memset(s.authMsg, 0, sizeof(s.authMsg));
          s.inUse = true;
          s.sock = clientSock;
          s.peerIp = peerAddr.sin_addr.s_addr;
          s.peerPort = ntohs(peerAddr.sin_port);
          s.hasSessionKey = false;
          s.notifySeq = 8;
          s.authenticated = false;
          s.mediaOpened = false;
          s.mediaInfoNotifySent = false;
          s.challengeSent = false;
          s.pendingAckValid = false;
          s.rxUsed = 0;
          slot = &s;
          break;
        }
      }
      xSemaphoreGive(s_sendMutex);
    }
    if (!slot) {
      LOG_INF(TAG, "MiPlay session limit reached, rejecting connection");
      close(clientSock);
      continue;
    }

    if (!spawnTask(clientTaskEntry, "miplay_cli", 12288, slot, 5, 1)) {
      close(clientSock);
      if (xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
        slot->inUse = false;
        slot->sock = -1;
        xSemaphoreGive(s_sendMutex);
      }
    }
  }

  close(sock);
  s_listenSock = -1;
  LOG_INF(TAG, "TCP listener task exited");
}

void clientTaskBody(Session* sess) {
  if (!sess) return;
  const int clientSock = sess->sock;
  uint8_t* decBuf = static_cast<uint8_t*>(psramAlloc(kRxCap));
  if (!decBuf) {
    LOG_ERR(TAG, "No PSRAM for client decrypt buffer");
    if (xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
      sess->inUse = false;
      sess->sock = -1;
      close(clientSock);
      xSemaphoreGive(s_sendMutex);
    }
    return;
  }

  struct sockaddr_in localAddr;
  socklen_t addrLen = sizeof(localAddr);
  memset(&localAddr, 0, sizeof(localAddr));
  getsockname(clientSock, reinterpret_cast<struct sockaddr*>(&localAddr), &addrLen);
  const uint32_t localIp = localAddr.sin_addr.s_addr;
  const uint16_t localPort = ntohs(localAddr.sin_port);

  deriveSessionKey(sess->peerIp, sess->peerPort, localIp, localPort, sess);
  generateAuthMsg(sess);

  // DEVICE_ID(0x28): 14-digit numeric id = first 8 bytes of MD5(12 uppercase MAC hex) BE mod 10^14.
  {
    uint8_t md5[16];
    char macHex[20];
    const int mlen = snprintf(macHex, sizeof(macHex), "%02X%02X%02X%02X%02X%02X", s_mac[0], s_mac[1], s_mac[2],
                              s_mac[3], s_mac[4], s_mac[5]);
    md5Raw(macHex, static_cast<size_t>(mlen), md5);
    uint64_t numId = 0;
    for (int i = 0; i < 8; ++i) numId = (numId << 8) | md5[i];
    numId %= 100000000000000ULL;
    char didStr[16];
    snprintf(didStr, sizeof(didStr), "%014llu", static_cast<unsigned long long>(numId));
    sendPlainCmd(sess, kCmdSafetyChallenge, 4, reinterpret_cast<const uint8_t*>(didStr), strlen(didStr));
    LOG_INF(TAG, "-> DEVICE_ID(0x28) seq=4 sent, localPort=%u", localPort);
  }

  bool closeConn = false;
  while (shared::running.load(std::memory_order_acquire) && !closeConn) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(clientSock, &rfds);
    struct timeval tv = {0, 500000};
    const int sr = select(clientSock + 1, &rfds, nullptr, nullptr, &tv);
    if (sr < 0) {
      if (!shared::running.load()) break;
      if (errno == EINTR) continue;
      break;
    }
    if (sr == 0 || !FD_ISSET(clientSock, &rfds)) continue;

    if (sess->rxUsed >= kRxCap) sess->rxUsed = 0;
    const int n = static_cast<int>(recv(clientSock, sess->rxBuf + sess->rxUsed, kRxCap - sess->rxUsed, 0));
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    sess->rxUsed += static_cast<size_t>(n);

    while (sess->rxUsed >= kFrameHdrLen) {
      uint8_t* buf = sess->rxBuf;
      if (buf[0] != kFrameMagic) {
        size_t skip = 1;
        while (skip < sess->rxUsed && buf[skip] != kFrameMagic) ++skip;
        memmove(buf, buf + skip, sess->rxUsed - skip);
        sess->rxUsed -= skip;
        continue;
      }
      const uint8_t outerType = buf[1];
      const uint16_t cmd = static_cast<uint16_t>((buf[1] << 8) | buf[2]);
      const uint16_t seq = static_cast<uint16_t>((buf[3] << 8) | buf[4]);
      const uint32_t plen = be32(buf + 5);
      if (plen > kMaxPayload || !(outerType == 0x00 || outerType == 0x04 || outerType == 0x14)) {
        memmove(buf, buf + 1, sess->rxUsed - 1);
        --sess->rxUsed;
        continue;
      }
      const size_t total = kFrameHdrLen + plen;
      if (sess->rxUsed < total) break;

      const uint8_t* origPayload = buf + kFrameHdrLen;
      bool wasEncrypted = false;
      int decLen = 0;
      bool decryptFailed = false;
      if (sess->hasSessionKey && plen >= 9 && origPayload[0] == 0x00 && origPayload[1] == 0x07 &&
          origPayload[2] == 0x01 && origPayload[3] == 0xE0) {
        decLen = safetyDecrypt(origPayload, plen, sess->aesKey, sess->decIv, decBuf, kRxCap);
        if (decLen >= 0) {
          wasEncrypted = true;
        } else {
          decryptFailed = true;
          LOG_ERR(TAG, "safetyDecrypt failed cmd=0x%04X plen=%lu", cmd, static_cast<unsigned long>(plen));
        }
      }

      if (!decryptFailed) {
        handleSessionFrame(sess, cmd, seq, outerType, origPayload, plen, decBuf, decLen, wasEncrypted, closeConn);
      }
      if (sess->rxUsed >= total) {
        memmove(buf, buf + total, sess->rxUsed - total);
        sess->rxUsed -= total;
      } else {
        sess->rxUsed = 0;
      }
      if (closeConn) break;
    }
  }

  free(decBuf);
  // Serialize socket close with encrypted/plain senders: clear slot under s_sendMutex
  // before close() so accept() fd reuse cannot race a sender.
  bool allGone = true;
  if (xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(3000)) == pdTRUE) {
    sess->inUse = false;
    sess->sock = -1;
    sess->hasSessionKey = false;
    sess->authenticated = false;
    sess->mediaOpened = false;
    sess->pendingAckValid = false;
    sess->rxUsed = 0;
    close(clientSock);
    refreshConnectedFlagsLocked();
    for (const auto& s : s_sessions) {
      if (s.inUse && s.authenticated) allGone = false;
    }
    xSemaphoreGive(s_sendMutex);
  } else {
    close(clientSock);
  }

  if (allGone) {
    // All authenticated sessions gone: invalidate media/RTSP loops so they self-exit.
    s_mediaGen.fetch_add(1, std::memory_order_acq_rel);
    shared::mediaActive.store(false, std::memory_order_release);
    lockState();
    snap.mediaActive = false;
    unlockState();
  }
  LOG_INF(TAG, "MiPlay client session task ended");
}

void clientTaskEntry(void* arg) {
  clientTaskBody(static_cast<Session*>(arg));
  taskDoneAndDelete();
}

void tcpListenerTaskEntry(void* arg) {
  (void)arg;
  tcpListenerTaskBody();
  taskDoneAndDelete();
}

// ---------------------------------------------------------------------------
// RTSP / WFD session (ported from speaker miplay.c miplay_rtsp_run)
// ---------------------------------------------------------------------------

struct RtspReader {
  char* buf = nullptr;  // PSRAM, kRtspBufSize
  size_t used = 0;
};

const char* rtspFindHeaderValue(const char* headers, const char* name) {
  const size_t nameLen = strlen(name);
  const char* line = headers;
  while (line && *line) {
    const char* lineEnd = strstr(line, "\r\n");
    if (!lineEnd || lineEnd == line) break;
    if (static_cast<size_t>(lineEnd - line) > nameLen && strncasecmp(line, name, nameLen) == 0) {
      const char* colon = line + nameLen;
      while (colon < lineEnd && (*colon == ' ' || *colon == '\t')) ++colon;
      if (colon < lineEnd && *colon == ':') {
        const char* value = colon + 1;
        while (value < lineEnd && (*value == ' ' || *value == '\t')) ++value;
        return value;
      }
    }
    line = lineEnd + 2;
  }
  return nullptr;
}

bool rtspIsMessageStart(const char* p, size_t n) {
  static const char* const methods[] = {
      "OPTIONS ",  "GET_PARAMETER ", "SET_PARAMETER ", "SETUP ",         "PLAY ",
      "TEARDOWN ", "PAUSE ",         "TIME_OFFSET ",   "VIDEO_LATENCY ",
  };
  if (!p || n == 0) return false;
  if (n >= 7 && memcmp(p, "RTSP/1.", 7) == 0) return true;
  for (const char* m : methods) {
    const size_t ml = strlen(m);
    if (n >= ml && memcmp(p, m, ml) == 0) return true;
  }
  return false;
}

int rtspFindMessageStart(const char* buf, size_t n) {
  if (!buf || n == 0) return -1;
  if (rtspIsMessageStart(buf, n)) return 0;
  for (size_t i = 0; i + 2 < n; ++i) {
    if (buf[i] == '\r' && buf[i + 1] == '\n' && rtspIsMessageStart(buf + i + 2, n - i - 2)) {
      return static_cast<int>(i + 2);
    }
  }
  return -1;
}

// Returns 1 = complete message, 0 = closed, -1 = timeout (errno EAGAIN) or fatal error.
int rtspReadMsg(RtspReader& r, int sock, char* headers, size_t hdrMax, char* body, size_t bodyMax, int* bodyLen) {
  headers[0] = '\0';
  body[0] = '\0';
  *bodyLen = 0;

  while (r.used < kRtspBufSize - 1) {
    r.buf[r.used] = '\0';
    while (r.used >= 4 && static_cast<uint8_t>(r.buf[0]) == 0x24) {
      const uint16_t rtpLen =
          static_cast<uint16_t>((static_cast<uint8_t>(r.buf[2]) << 8) | static_cast<uint8_t>(r.buf[3]));
      if (r.used < static_cast<size_t>(4 + rtpLen)) break;
      const size_t skip = 4 + rtpLen;
      memmove(r.buf, r.buf + skip, r.used - skip);
      r.used -= skip;
      r.buf[r.used] = '\0';
    }
    if (static_cast<uint8_t>(r.buf[0]) == 0x24) {
      const int n = recv(sock, r.buf + r.used, kRtspBufSize - 1 - r.used, 0);
      if (n <= 0) {
        const int e = errno;
        errno = e;
        return n == 0 ? 0 : -1;
      }
      r.used += static_cast<size_t>(n);
      continue;
    }

    if (r.used > 0 && !rtspIsMessageStart(r.buf, r.used)) {
      const int next = rtspFindMessageStart(r.buf, r.used);
      if (next > 0) {
        memmove(r.buf, r.buf + next, r.used - static_cast<size_t>(next));
        r.used -= static_cast<size_t>(next);
        r.buf[r.used] = '\0';
        continue;
      }
      if (strstr(r.buf, "\r\n")) {
        r.used = 0;
        r.buf[0] = '\0';
        continue;
      }
    }

    char* hdrEnd = strstr(r.buf, "\r\n\r\n");
    if (!hdrEnd) {
      const int n = recv(sock, r.buf + r.used, kRtspBufSize - 1 - r.used, 0);
      if (n <= 0) {
        const int e = errno;
        errno = e;
        return n == 0 ? 0 : -1;
      }
      r.used += static_cast<size_t>(n);
      continue;
    }

    const size_t hdrLen = static_cast<size_t>(hdrEnd - r.buf) + 4;
    if (hdrLen >= hdrMax) {
      errno = EMSGSIZE;
      return -1;
    }
    memcpy(headers, r.buf, hdrLen);
    headers[hdrLen] = '\0';

    int contentLen = 0;
    const char* cl = rtspFindHeaderValue(headers, "Content-Length");
    if (cl) {
      contentLen = atoi(cl);
    } else if (r.used > hdrLen) {
      const size_t rest = r.used - hdrLen;
      if (!rtspIsMessageStart(r.buf + hdrLen, rest)) {
        const int next = rtspFindMessageStart(r.buf + hdrLen, rest);
        contentLen = (next > 0) ? next : static_cast<int>(rest);
      }
    }

    if (contentLen < 0 || hdrLen + static_cast<size_t>(contentLen) >= kRtspBufSize) {
      errno = EMSGSIZE;
      return -1;
    }

    while (static_cast<int>(r.used - hdrLen) < contentLen && r.used < kRtspBufSize - 1) {
      const int n2 = recv(sock, r.buf + r.used, kRtspBufSize - 1 - r.used, 0);
      if (n2 == 0) return 0;
      if (n2 < 0) {
        const int e = errno;
        errno = e;
        return -1;
      }
      r.used += static_cast<size_t>(n2);
      r.buf[r.used] = '\0';
    }
    if (static_cast<int>(r.used - hdrLen) < contentLen) {
      errno = EMSGSIZE;
      return -1;
    }

    const size_t copy = static_cast<size_t>(contentLen) < bodyMax - 1 ? static_cast<size_t>(contentLen) : bodyMax - 1;
    memcpy(body, r.buf + hdrLen, copy);
    body[copy] = '\0';
    *bodyLen = static_cast<int>(copy);

    const size_t total = hdrLen + static_cast<size_t>(contentLen);
    memmove(r.buf, r.buf + total, r.used - total);
    r.used -= total;
    r.buf[r.used] = '\0';
    return 1;
  }
  errno = EMSGSIZE;
  return -1;
}

bool rtspSendRaw(int sock, const char* buf, int len) {
  int sent = 0;
  while (sent < len) {
    const int n = send(sock, buf + sent, len - sent, MSG_NOSIGNAL);
    if (n <= 0) return false;
    sent += n;
  }
  return true;
}

void rtspSendReq(int sock, const char* method, const char* url, const char* extra, int cseq) {
  char req[512];
  int len = snprintf(req, sizeof(req),
                     "%s %s RTSP/1.0\r\n"
                     "User-Agent: stagefright/1.1 (Linux;Android 4.1)\r\n"
                     "CSeq: %d\r\n"
                     "%s"
                     "\r\n",
                     method, url, cseq, extra ? extra : "");
  if (len > static_cast<int>(sizeof(req)) - 1) len = static_cast<int>(sizeof(req)) - 1;
  if (len > 0) rtspSendRaw(sock, req, len);
}

void rtspSendResp(int sock, int cseq, const char* bodyText) {
  char resp[1024];
  int len = 0;
  if (bodyText) {
    len = snprintf(resp, sizeof(resp),
                   "RTSP/1.0 200 OK\r\n"
                   "User-Agent: stagefright/1.1 (Linux;Android 4.1)\r\n"
                   "CSeq: %d\r\n"
                   "Content-Length: %d\r\n"
                   "\r\n%s",
                   cseq, static_cast<int>(strlen(bodyText)), bodyText);
  } else {
    len = snprintf(resp, sizeof(resp),
                   "RTSP/1.0 200 OK\r\n"
                   "User-Agent: stagefright/1.1 (Linux;Android 4.1)\r\n"
                   "CSeq: %d\r\n"
                   "\r\n",
                   cseq);
  }
  if (len > static_cast<int>(sizeof(resp)) - 1) len = static_cast<int>(sizeof(resp)) - 1;
  if (len > 0) rtspSendRaw(sock, resp, len);
}

void rtspSendOptionsResp(int sock, int cseq, const char* authAckHex) {
  char resp[512];
  int len = 0;
  if (authAckHex && authAckHex[0]) {
    len = snprintf(resp, sizeof(resp),
                   "RTSP/1.0 200 OK\r\n"
                   "User-Agent: stagefright/1.1 (Linux;Android 4.1)\r\n"
                   "CSeq: %d\r\n"
                   "Public: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n"
                   "authKeyType:2\r\n"
                   "authAlgorithmVal:4\r\n"
                   "authMsgAck:%s\r\n"
                   "\r\n",
                   cseq, authAckHex);
  } else {
    len = snprintf(resp, sizeof(resp),
                   "RTSP/1.0 200 OK\r\n"
                   "User-Agent: stagefright/1.1 (Linux;Android 4.1)\r\n"
                   "CSeq: %d\r\n"
                   "Public: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n"
                   "\r\n",
                   cseq);
  }
  if (len > 0) rtspSendRaw(sock, resp, len);
}

int rtspGetCseq(const char* headers) {
  const char* p = rtspFindHeaderValue(headers, "CSeq");
  return p ? atoi(p) : 0;
}

void rtspGetSession(const char* headers, char* out, size_t maxLen) {
  out[0] = '\0';
  const char* p = rtspFindHeaderValue(headers, "Session");
  if (!p) return;
  size_t i = 0;
  while (*p && *p != '\r' && *p != ';' && i + 1 < maxLen) out[i++] = *p++;
  out[i] = '\0';
}

const char* const kWfdAudioCaps =
    "wfd_audio_codecs_v2: 15 3 3\r\n"
    "wfd_video_formats: none\r\n"
    "wfd_video_enctype: none\r\n"
    "wfd_video_gamuttype: none\r\n"
    "wfd_video_bitrate: none\r\n"
    "wfd_current_video_info: none\r\n"
    "wfd_client_rtp_ports: RTP/AVP/TCP;interleaved mode=play\r\n"
    "miplay_support_image: none\r\n"
    "wfd_standby_resume_capability: supported\r\n"
    "wfd_content_SP_protection: 4 1 256 3 1 1 0 0\r\n"
    "wfd_support_secure_win:enable\r\n"
    "device_info: -1 -1 -1 -1 -1 -1 -1\r\n";

struct ImageDrainArg {
  int sock;
  uint32_t generation;
};

void imageDrainTaskBody(int sock, uint32_t generation) {
  struct timeval tv = {1, 0};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  uint8_t buf[1024];
  while (shared::running.load(std::memory_order_acquire) && s_mediaGen.load() == generation) {
    const int n = recv(sock, buf, sizeof(buf), 0);
    if (n > 0) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
    break;
  }
  close(sock);
}

void imageDrainTaskEntry(void* arg) {
  auto* darg = static_cast<ImageDrainArg*>(arg);
  const int sock = darg ? darg->sock : -1;
  const uint32_t gen = darg ? darg->generation : 0;
  free(darg);
  if (sock >= 0) imageDrainTaskBody(sock, gen);
  taskDoneAndDelete();
}

struct MediaArg {
  int mediaSock;
  uint32_t generation;
  bool hasStreamKey;
  uint8_t streamKey[16];
};

void mediaTaskEntry(void* arg);

struct RtspArg {
  char host[64];
  int port;
  uint32_t generation;
};

void rtspTaskBody(RtspArg& a) {
  const uint32_t generation = a.generation;
  int rtspSock = -1;
  int imageSock = -1;
  int multiSock = -1;
  int imagePort = 0;
  int multiPort = 0;
  char* headers = static_cast<char*>(psramAlloc(kRtspBufSize));
  char* body = static_cast<char*>(psramAlloc(kRtspBufSize));
  RtspReader reader;
  reader.buf = static_cast<char*>(psramAlloc(kRtspBufSize));

  bool hasKeySnap = false;
  uint8_t keySnap[16] = {};
  portENTER_CRITICAL(&keySpin);
  hasKeySnap = hasStreamKey;
  if (hasKeySnap) memcpy(keySnap, streamKey, 16);
  portEXIT_CRITICAL(&keySpin);

  if (!headers || !body || !reader.buf) {
    LOG_ERR(TAG, "[RTSP] buffer alloc failed");
    goto cleanup;
  }

  for (int attempt = 0; attempt < 3 && shared::running.load() && s_mediaGen.load() == generation; ++attempt) {
    if (attempt > 0) vTaskDelay(pdMS_TO_TICKS(250));
    rtspSock = connectTcpTimeout(a.host, a.port, 3000);
    if (rtspSock >= 0) {
      LOG_INF(TAG, "[RTSP] Connected to %s:%d", a.host, a.port);
      break;
    }
  }
  if (rtspSock < 0) {
    LOG_ERR(TAG, "[RTSP] Connect to %s:%d failed", a.host, a.port);
    goto cleanup;
  }

  {
    struct timeval tvRcv = {2, 0}, tvSnd = {5, 0};
    setsockopt(rtspSock, SOL_SOCKET, SO_RCVTIMEO, &tvRcv, sizeof(tvRcv));
    setsockopt(rtspSock, SOL_SOCKET, SO_SNDTIMEO, &tvSnd, sizeof(tvSnd));
  }

  {
    char sessionId[32] = {};
    char presUrl[160] = "rtsp://localhost/wfd1.0/streamid=0";
    int cseq = 1;
    bool sentOptions = false;
    int rtspState = 0;  // 0=handshake, 1=setup_sent, 2=playing
    int cseqOfOptions = 0, cseqOfGetParam = 0, cseqOfSetup = 0, cseqOfPlay = 0;

    while (shared::running.load() && s_mediaGen.load() == generation && rtspState < 2) {
      int bodyLen = 0;
      const int ret = rtspReadMsg(reader, rtspSock, headers, kRtspBufSize, body, kRtspBufSize, &bodyLen);
      if (ret <= 0) {
        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        break;
      }
      const int peerCseq = rtspGetCseq(headers);
      const bool isResp = strncmp(headers, "RTSP/1.0 ", 9) == 0;

      if (isResp) {
        if (peerCseq == cseqOfOptions && strstr(headers, "200")) {
          LOG_INF(TAG, "[RTSP] <- OPTIONS 200");
        } else if (peerCseq == cseqOfGetParam && strstr(headers, "200")) {
          cseqOfGetParam = 0;
        } else if (peerCseq == cseqOfSetup && strstr(headers, "200")) {
          rtspGetSession(headers, sessionId, sizeof(sessionId));
          char playExtra[80];
          snprintf(playExtra, sizeof(playExtra), "Session: %s\r\n", sessionId);
          cseqOfSetup = 0;
          rtspSendReq(rtspSock, "PLAY", presUrl, playExtra, cseq);
          cseqOfPlay = cseq++;
          LOG_INF(TAG, "[RTSP] -> PLAY cseq=%d", cseqOfPlay);
        } else if (peerCseq == cseqOfPlay && strstr(headers, "200")) {
          rtspState = 2;
          LOG_INF(TAG, "[RTSP] <- PLAY 200 stream started");
        }
        continue;
      }

      char method[32] = {};
      sscanf(headers, "%31s", method);

      if (strcmp(method, "OPTIONS") == 0) {
        char authAckHex[65] = {};
        const char* phoneAuth = rtspFindHeaderValue(headers, "authMsg");
        char mk[17];
        bool hasMk;
        portENTER_CRITICAL(&keySpin);
        memcpy(mk, mirrorAuthKey, sizeof(mk));
        hasMk = hasMirrorAuthKey;
        portEXIT_CRITICAL(&keySpin);
        if (phoneAuth && hasMk && strlen(phoneAuth) >= 16) {
          uint8_t hash[32];
          hmacSha256(reinterpret_cast<const uint8_t*>(mk), 16, reinterpret_cast<const uint8_t*>(phoneAuth), 16, hash);
          hexLower(hash, 32, authAckHex);
        }
        rtspSendOptionsResp(rtspSock, peerCseq, authAckHex);

        if (!sentOptions) {
          char rtspChal[33];
          uint8_t rb[16];
          for (int i = 0; i < 16; i += 4) {
            const uint32_t r = esp_random();
            memcpy(rb + i, &r, 4);
          }
          hexLower(rb, 16, rtspChal);
          char extra[160];
          snprintf(extra, sizeof(extra),
                   "Require: org.wfa.wfd1.0\r\n"
                   "lib_version: audio-display-release2.1 %s\r\n"
                   "authMsg:%s\r\n",
                   kReceiverVersion, rtspChal);
          rtspSendReq(rtspSock, "OPTIONS", "*", extra, cseq);
          cseqOfOptions = cseq++;
          sentOptions = true;
        }
      } else if (strcmp(method, "rtp_ports") == 0) {
        if (peerCseq == cseqOfGetParam) {
          cseqOfGetParam = 0;
        } else {
          rtspSendResp(rtspSock, peerCseq, kWfdAudioCaps);
        }
      } else if (strcmp(method, "GET_PARAMETER") == 0) {
        if (strstr(body, "wfd_audio_codecs") || strstr(body, "wfd_client_rtp_ports") ||
            strstr(body, "session_enable") || strstr(body, "wfd_support_secure_win")) {
          // Phone expects image + multi TCP channels connected BEFORE capabilities reply.
          if (imageSock < 0) {
            const int isock = connectTcpTimeout(a.host, a.port, 3000);
            const int msock = connectTcpTimeout(a.host, a.port, 3000);
            if (isock >= 0 && msock >= 0) {
              struct sockaddr_in localAddr;
              socklen_t al = sizeof(localAddr);
              getsockname(isock, reinterpret_cast<struct sockaddr*>(&localAddr), &al);
              imagePort = ntohs(localAddr.sin_port);
              getsockname(msock, reinterpret_cast<struct sockaddr*>(&localAddr), &al);
              multiPort = ntohs(localAddr.sin_port);

              auto* darg = static_cast<ImageDrainArg*>(malloc(sizeof(ImageDrainArg)));
              bool handedOver = false;
              if (darg) {
                darg->sock = isock;
                darg->generation = generation;
                if (spawnTask(imageDrainTaskEntry, "img_drain", 4096, darg, 3, 1)) {
                  handedOver = true;
                } else {
                  free(darg);
                }
              }
              if (handedOver) {
                imageSock = -1;  // owned by drain task now
                multiSock = msock;
                LOG_INF(TAG, "[RTSP] data sockets image=%d multi=%d connected", imagePort, multiPort);
              } else {
                close(isock);
                close(msock);
              }
            } else {
              if (isock >= 0) close(isock);
              if (msock >= 0) close(msock);
            }
          }
          rtspSendResp(rtspSock, peerCseq, kWfdAudioCaps);
        } else {
          rtspSendResp(rtspSock, peerCseq, nullptr);
        }
      } else if (strcmp(method, "SET_PARAMETER") == 0) {
        const char* purl = strstr(body, "wfd_presentation_URL:");
        if (purl) {
          purl += 21;
          while (*purl == ' ') ++purl;
          size_t i = 0;
          while (purl[i] && purl[i] != ' ' && purl[i] != '\r' && purl[i] != '\n' && i + 1 < sizeof(presUrl)) {
            presUrl[i] = purl[i];
            ++i;
          }
          presUrl[i] = '\0';
        }
        rtspSendResp(rtspSock, peerCseq, nullptr);

        if (strstr(body, "wfd_trigger_method: SETUP")) {
          char extra[192];
          if (imagePort > 0 && multiPort > 0) {
            snprintf(extra, sizeof(extra),
                     "Transport: RTP/AVP/TCP;interleaved=0-1\r\n"
                     "MultiPort: image_port=%d;multi_port=%d\r\n",
                     imagePort, multiPort);
          } else {
            snprintf(extra, sizeof(extra), "Transport: RTP/AVP/TCP;interleaved=0-1\r\n");
          }
          rtspSendReq(rtspSock, "SETUP", presUrl, extra, cseq);
          cseqOfSetup = cseq++;
          rtspState = 1;
          LOG_INF(TAG, "[RTSP] -> SETUP cseq=%d", cseqOfSetup);
        }
      } else if (strcmp(method, "PLAY") == 0) {
        rtspSendResp(rtspSock, peerCseq, nullptr);
        rtspState = 2;
      } else if (strcmp(method, "TEARDOWN") == 0) {
        rtspSendResp(rtspSock, peerCseq, nullptr);
        goto cleanup;
      } else {
        rtspSendResp(rtspSock, peerCseq, nullptr);
      }
    }

    if (rtspState >= 2 && shared::running.load() && s_mediaGen.load() == generation) {
      if (multiSock < 0) multiSock = connectTcpTimeout(a.host, a.port, 3000);
      if (multiSock >= 0) {
        auto* marg = static_cast<MediaArg*>(malloc(sizeof(MediaArg)));
        bool launched = false;
        if (marg) {
          marg->mediaSock = multiSock;
          marg->generation = generation;
          marg->hasStreamKey = hasKeySnap;
          memcpy(marg->streamKey, keySnap, 16);
          if (spawnTask(mediaTaskEntry, "miplay_media", 16384, marg, 6, 1)) {
            launched = true;
          } else {
            free(marg);
          }
        }
        if (launched) {
          multiSock = -1;  // media task owns it exclusively
          LOG_INF(TAG, "[RTSP] media task launched");
        }
      } else {
        LOG_ERR(TAG, "[RTSP] multi channel unavailable");
      }

      // Keepalive loop on rtspSock (owned solely by this task).
      while (shared::running.load() && s_mediaGen.load() == generation && !s_mediaRestartPending.load()) {
        int bodyLen = 0;
        const int ret = rtspReadMsg(reader, rtspSock, headers, kRtspBufSize, body, kRtspBufSize, &bodyLen);
        if (ret <= 0) {
          if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
          break;
        }
        const int peerCseq = rtspGetCseq(headers);
        if (strncmp(headers, "RTSP/1.0 ", 9) == 0) continue;
        char method[32] = {};
        sscanf(headers, "%31s", method);
        if (strcmp(method, "TEARDOWN") == 0) {
          rtspSendResp(rtspSock, peerCseq, nullptr);
          // Explicit stream teardown ends the media generation, but NOT MiPlay itself.
          if (s_mediaGen.load() == generation) s_mediaGen.fetch_add(1);
          break;
        }
        rtspSendResp(rtspSock, peerCseq, nullptr);
      }
    }
  }

cleanup:
  free(headers);
  free(body);
  free(reader.buf);
  if (rtspSock >= 0) close(rtspSock);
  if (imageSock >= 0) close(imageSock);
  if (multiSock >= 0) close(multiSock);

  portENTER_CRITICAL(&s_rtspMux);
  if (s_rtspActiveGen.load() == static_cast<int>(generation)) {
    s_rtspActiveGen.store(0);
    if (shared::running.load() && s_mediaGen.load() == generation) {
      s_mediaRestartPending.store(true, std::memory_order_release);
    }
  }
  portEXIT_CRITICAL(&s_rtspMux);
  LOG_INF(TAG, "[RTSP] session ended (gen=%lu)", static_cast<unsigned long>(generation));
  vTaskDelay(pdMS_TO_TICKS(250));
}

void rtspTaskEntry(void* arg) {
  auto* a = static_cast<RtspArg*>(arg);
  if (a) {
    rtspTaskBody(*a);
    free(a);
  }
  taskDoneAndDelete();
}

bool startRtspSession(const char* host, int port, bool force) {
  if (!shared::running.load() || !host || !host[0] || port <= 0) return false;

  portENTER_CRITICAL(&s_rtspMux);
  if (!force && s_rtspActiveGen.load() != 0) {
    portEXIT_CRITICAL(&s_rtspMux);
    return false;
  }
  snprintf(s_rtspHostSaved, sizeof(s_rtspHostSaved), "%s", host);
  s_rtspPortSaved = port;
  s_rtspActiveGen.store(-1);  // reservation so concurrent callers do not race
  portEXIT_CRITICAL(&s_rtspMux);

  const uint32_t gen = s_mediaGen.fetch_add(1, std::memory_order_acq_rel) + 1;
  shared::audioPaused.store(false, std::memory_order_release);
  shared::ringClear();
  s_mediaRestartPending.store(false, std::memory_order_release);

  auto* rarg = static_cast<RtspArg*>(malloc(sizeof(RtspArg)));
  bool ok = false;
  if (rarg) {
    snprintf(rarg->host, sizeof(rarg->host), "%s", host);
    rarg->port = port;
    rarg->generation = gen;
    ok = spawnTask(rtspTaskEntry, "miplay_rtsp", 12288, rarg, 4, 1);
    if (!ok) free(rarg);
  }
  portENTER_CRITICAL(&s_rtspMux);
  s_rtspActiveGen.store(ok ? static_cast<int>(gen) : 0);
  portEXIT_CRITICAL(&s_rtspMux);

  LOG_INF(TAG, "[RTSP] start %s:%d gen=%lu force=%d ok=%d", host, port, static_cast<unsigned long>(gen), (int)force,
          (int)ok);
  return ok;
}

void tryRestartRtsp(const char* reason) {
  char host[64];
  int port = 0;
  portENTER_CRITICAL(&s_rtspMux);
  if (s_rtspActiveGen.load() != 0 || s_rtspPortSaved <= 0 || !s_rtspHostSaved[0]) {
    portEXIT_CRITICAL(&s_rtspMux);
    return;
  }
  snprintf(host, sizeof(host), "%s", s_rtspHostSaved);
  port = s_rtspPortSaved;
  portEXIT_CRITICAL(&s_rtspMux);
  LOG_INF(TAG, "[RTSP] tryRestartRtsp (%s) -> %s:%d", reason ? reason : "", host, port);
  startRtspSession(host, port, false);
}

// ---------------------------------------------------------------------------
// RTP -> TS (PID 0x1100) -> PES AES-128-CBC prefix -> Helix AAC -> mono 16 kHz
// ---------------------------------------------------------------------------

struct PesDecryptState {
  uint8_t iv[16] = {};
  int remaining = 0;
};

bool pesExtractIv(const uint8_t* pes, size_t pesLen, uint8_t iv[16]) {
  if (pesLen < 9 || !(pes[7] & 0x01)) return false;
  const size_t cursor = 9 + pes[8];
  if (cursor + 17 > pesLen) return false;
  if (!(pes[cursor] & 0x80)) return false;
  memcpy(iv, pes + cursor + 1, 16);
  return true;
}

struct AacPipeline {
  HAACDecoder dec = nullptr;
  uint8_t* aacBuf = nullptr;  // kAacBufCap
  size_t aacLen = 0;
  int16_t* pcmOut = nullptr;   // 4096 shorts (max output from Helix with SBR)
  int16_t* monoBuf = nullptr;  // 4097: [0] = prev last sample, [1..perCh] = current mono
  int16_t* out16k = nullptr;   // 4096 shorts
  int64_t posQ = 0;            // Q32 read position relative to monoBuf[0]
  int16_t savedPrev = 0;
  bool hasPrev = false;
  uint32_t lastRate = 0;
  float lp1 = 0.0f, lp2 = 0.0f;  // two-pole anti-aliasing low-pass state (~8 kHz Nyquist)
};

void decodeAvailableAac(AacPipeline& p) {
  size_t consumed = 0;
  int framesThisCall = 0;
  while (p.aacLen - consumed >= 7 && framesThisCall < 32) {
    const uint8_t* base = p.aacBuf + consumed;
    const size_t rem = p.aacLen - consumed;
    size_t sync = 0;
    while (sync + 1 < rem && !(base[sync] == 0xFF && (base[sync + 1] & 0xF6) == 0xF0)) ++sync;
    if (sync + 1 >= rem) {
      // Keep a trailing 0xFF so a sync word split across packets is not lost.
      const size_t keep = (rem > 0 && base[rem - 1] == 0xFF) ? 1 : 0;
      consumed = p.aacLen - keep;
      break;
    }
    consumed += sync;
    const uint8_t* adts = p.aacBuf + consumed;
    const size_t rem2 = p.aacLen - consumed;
    const int frameLen = ((adts[3] & 0x03) << 11) | (adts[4] << 3) | (adts[5] >> 5);
    if (frameLen < 7 || frameLen > 8192) {
      consumed += 1;
      continue;
    }
    if (rem2 < static_cast<size_t>(frameLen)) break;

    unsigned char* inPtr = const_cast<unsigned char*>(adts);
    int bytesLeft = frameLen;
    const int err = AACDecode(p.dec, &inPtr, &bytesLeft, p.pcmOut);
    if (err == 0) {
      AACFrameInfo info;
      memset(&info, 0, sizeof(info));
      AACGetLastFrameInfo(p.dec, &info);
      int nCh = info.nChans;
      if (nCh < 1) nCh = 1;
      if (nCh > 2) nCh = 2;
      int perCh = info.outputSamps / nCh;
      if (perCh > 2048) perCh = 2048;
      if (perCh >= 1 && info.outputSamps > 0) {
        const uint32_t rate = info.sampRateOut > 0 ? static_cast<uint32_t>(info.sampRateOut) : 44100u;
        // Anti-aliasing low-pass before decimating to 16 kHz (Nyquist = 8 kHz).
        // Pure linear interpolation alone lets >8 kHz energy fold into the band;
        // two cascaded 1-pole stages at fc ~8 kHz (2*pi*fc ~ 50000 rad/s, 16 kHz Nyquist) give
        // gentle -12 dB/oct attenuation of out-of-band energy at trivial cost.
        const float alpha = 1.0f / (1.0f + static_cast<float>(rate) / 50000.0f);
        float lp1 = p.lp1, lp2 = p.lp2;
        if (!p.hasPrev || p.lastRate != rate) lp1 = lp2 = 0.0f;
        for (int i = 0; i < perCh; ++i) {
          int32_t acc = p.pcmOut[i * nCh];
          if (nCh == 2) acc += p.pcmOut[i * 2 + 1];
          acc >>= (nCh == 2 ? 1 : 0);
          if (acc > 32767) acc = 32767;
          if (acc < -32768) acc = -32768;
          lp1 += alpha * (static_cast<float>(acc) - lp1);
          lp2 += alpha * (lp1 - lp2);
          p.monoBuf[1 + i] = static_cast<int16_t>(lp2);
        }
        p.lp1 = lp1;
        p.lp2 = lp2;
        if (!p.hasPrev || p.lastRate != rate) {
          p.posQ = 1LL << 32;  // start at first real sample (monoBuf[1])
        }
        p.monoBuf[0] = p.hasPrev ? p.savedPrev : p.monoBuf[1];
        p.lastRate = rate;

        const uint64_t stepQ = (static_cast<uint64_t>(rate) << 32) / 16000ULL;
        const int avail = perCh + 1;
        size_t outCount = 0;
        while (outCount + 4 < 4096) {
          const int64_t idx = p.posQ >> 32;
          if (idx < 0 || idx + 1 >= avail) break;
          const uint32_t frac = static_cast<uint32_t>(static_cast<uint64_t>(p.posQ) & 0xFFFFFFFFULL);
          const int32_t s0 = p.monoBuf[idx];
          const int32_t s1 = p.monoBuf[idx + 1];
          const int64_t interp = s0 + ((static_cast<int64_t>(s1 - s0) * static_cast<int64_t>(frac)) >> 32);
          p.out16k[outCount++] = static_cast<int16_t>(interp);
          p.posQ += static_cast<int64_t>(stepQ);
        }
        if (outCount > 0) shared::ringWrite(p.out16k, outCount);
        p.posQ -= static_cast<int64_t>(perCh) << 32;
        p.savedPrev = p.monoBuf[perCh];
        p.hasPrev = true;
        ++framesThisCall;
        consumed += static_cast<size_t>(frameLen);
      } else {
        consumed += static_cast<size_t>(frameLen);
      }
    } else {
      consumed += 1;  // resync to next 0xFF sync candidate
    }
  }
  if (consumed > p.aacLen) consumed = p.aacLen;
  if (consumed > 0) {
    memmove(p.aacBuf, p.aacBuf + consumed, p.aacLen - consumed);
    p.aacLen -= consumed;
  }
}

void mediaTaskBody(MediaArg& a) {
  const int mediaSock = a.mediaSock;
  const uint32_t generation = a.generation;
  uint8_t key[16] = {};
  bool hasKey = a.hasStreamKey;
  if (hasKey) memcpy(key, a.streamKey, 16);

  uint8_t* rtpBuf = static_cast<uint8_t*>(psramAlloc(4608));
  uint8_t* tsBuf = static_cast<uint8_t*>(psramAlloc(8192));
  AacPipeline p;
  p.aacBuf = static_cast<uint8_t*>(psramAlloc(kAacBufCap));
  p.pcmOut = static_cast<int16_t*>(psramAlloc(4096 * sizeof(int16_t)));
  p.monoBuf = static_cast<int16_t*>(psramAlloc(4097 * sizeof(int16_t)));
  p.out16k = static_cast<int16_t*>(psramAlloc(4096 * sizeof(int16_t)));
  p.dec = AACInitDecoder();
  if (p.dec) p.aacLen = 0;

  if (!rtpBuf || !tsBuf || !p.aacBuf || !p.pcmOut || !p.monoBuf || !p.out16k || !p.dec) {
    LOG_ERR(TAG, "[MEDIA] alloc/decoder init failed");
    goto cleanup;
  }

  {
    int rcvBuf = 64 * 1024;
    setsockopt(mediaSock, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
    struct timeval tv = {0, 100000};  // 100ms: lets pause/stop apply promptly
    setsockopt(mediaSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  }

  {
    PesDecryptState pesSt;
    size_t tsCarry = 0;
    uint32_t pktCount = 0;
    bool playingReported = false;
    bool wasPausedPrev = false;
    bool socketClosed = false;

    while (shared::running.load() && s_mediaGen.load() == generation && !socketClosed) {
      uint8_t hdr[4];
      int got = 0;
      while (got < 4 && shared::running.load() && s_mediaGen.load() == generation) {
        const int n = static_cast<int>(recv(mediaSock, hdr + got, 4 - got, 0));
        if (n > 0) {
          got += n;
          continue;
        }
        if (n == 0) {
          socketClosed = true;
          break;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
        socketClosed = true;
        break;
      }
      if (socketClosed || !shared::running.load() || s_mediaGen.load() != generation) break;
      if (hdr[0] != 0x24) {
        memmove(hdr, hdr + 1, 3);
        int hGot = 0;
        while (hGot < 1 && shared::running.load() && s_mediaGen.load() == generation) {
          const int n = static_cast<int>(recv(mediaSock, hdr + 3, 1, 0));
          if (n > 0) {
            hGot = 1;
            break;
          }
          if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            socketClosed = true;
            break;
          }
        }
        if (socketClosed || hdr[0] != 0x24) continue;
      }

      const uint16_t rtpLen = static_cast<uint16_t>((hdr[2] << 8) | hdr[3]);
      if (rtpLen < 12 || rtpLen > 4096) continue;

      got = 0;
      while (got < rtpLen && shared::running.load() && s_mediaGen.load() == generation) {
        const int n = static_cast<int>(recv(mediaSock, rtpBuf + got, rtpLen - got, 0));
        if (n > 0) {
          got += n;
          continue;
        }
        if (n == 0) {
          socketClosed = true;
          break;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
        socketClosed = true;
        break;
      }
      if (socketClosed || !shared::running.load() || s_mediaGen.load() != generation) break;
      ++pktCount;

      if (!hasKey && (pktCount % 100 == 1)) {
        portENTER_CRITICAL(&keySpin);
        if (hasStreamKey) {
          hasKey = true;
          memcpy(key, streamKey, 16);
        }
        portEXIT_CRITICAL(&keySpin);
      }

      const uint8_t* tsData = rtpBuf;
      size_t tsLen = rtpLen;
      if ((rtpBuf[0] & 0xC0) == 0x80) {
        int hLen = 12 + (rtpBuf[0] & 0x0F) * 4;
        if (rtpBuf[0] & 0x10) {
          if (hLen + 4 <= rtpLen) {
            const int extWords = (rtpBuf[hLen + 2] << 8) | rtpBuf[hLen + 3];
            hLen += 4 + extWords * 4;
          }
        }
        int end = rtpLen;
        if (rtpBuf[0] & 0x20) end -= rtpBuf[rtpLen - 1];
        if (hLen >= end || end > rtpLen) {
          tsData = nullptr;
          tsLen = 0;
        } else {
          tsData = rtpBuf + hLen;
          tsLen = static_cast<size_t>(end - hLen);
        }
      }
      if (!tsData || tsLen == 0) continue;

      if (tsCarry + tsLen > 8192) tsCarry = 0;
      memcpy(tsBuf + tsCarry, tsData, tsLen);
      const size_t totalTs = tsCarry + tsLen;

      const bool paused = audioPaused.load(std::memory_order_acquire);
      if (paused) {
        if (!wasPausedPrev) {
          pesSt.remaining = 0;
          pesSt.iv[0] = 0;
        }
        p.aacLen = 0;
        p.hasPrev = false;
        p.posQ = 0;
      }
      wasPausedPrev = paused;

      size_t off = 0;
      while (off + kTsSize <= totalTs) {
        uint8_t* tp = tsBuf + off;
        if (tp[0] != kTsSync) {
          ++off;
          continue;
        }
        const uint16_t pid = static_cast<uint16_t>(((tp[1] & 0x1F) << 8) | tp[2]);
        const uint8_t afc = (tp[3] >> 4) & 0x03;
        const bool pusi = (tp[1] & 0x40) != 0;
        if (pid == kTargetPid && afc != 0 && afc != 2) {
          size_t payOff = 4;
          if (afc == 3) payOff = 5 + tp[4];
          if (payOff < kTsSize) {
            const size_t payLen = kTsSize - payOff;
            uint8_t* payload = tp + payOff;
            bool validPayload = true;
            size_t skipHdr = 0;

            if (pusi) {
              if (payLen >= 9 && payload[0] == 0 && payload[1] == 0 && payload[2] == 1 && payload[3] == 0xC0) {
                const uint16_t pesLen = static_cast<uint16_t>((payload[4] << 8) | payload[5]);
                size_t hdrLen = 9 + payload[8];
                if (hdrLen > payLen) hdrLen = payLen;
                if (pesExtractIv(payload, payLen, pesSt.iv)) {
                  int rem = (pesLen > 0) ? static_cast<int>(pesLen - static_cast<int>(hdrLen) + 6) : kEncryptPrefix;
                  if (rem > kEncryptPrefix) rem = kEncryptPrefix;
                  if (rem < 0) rem = 0;
                  pesSt.remaining = rem;
                } else {
                  pesSt.remaining = 0;
                }
                skipHdr = hdrLen;
              } else {
                pesSt.remaining = 0;
                validPayload = false;
              }
            }

            if (pesSt.remaining > 0) {
              const size_t start = pusi ? skipHdr : 0;
              int avail = static_cast<int>(payLen - start);
              int n = avail < pesSt.remaining ? avail : pesSt.remaining;
              n -= n % 16;
              if (n > 0) {
                if (hasKey) aesCbc(key, pesSt.iv, payload + start, payload + start, static_cast<size_t>(n), false);
                pesSt.remaining -= n;
              }
            }

            if (!paused && validPayload && skipHdr <= payLen) {
              const uint8_t* aacChunk = payload + skipHdr;
              const size_t chunkLen = payLen - skipHdr;
              if (p.aacLen + chunkLen > kAacBufCap) {
                p.aacLen = 0;  // overflow: drop stale partial data and resync on ADTS
                p.hasPrev = false;
                p.posQ = 0;
              }
              if (chunkLen <= kAacBufCap) {
                memcpy(p.aacBuf + p.aacLen, aacChunk, chunkLen);
                p.aacLen += chunkLen;
              }

              if (!playingReported) {
                playingReported = true;
                mediaActive.store(true, std::memory_order_release);
                lockState();
                snap.mediaActive = true;
                unlockState();
                if (!paused) setPlayState(PlayState::Playing);
              }
            }
          }
        }
        off += kTsSize;
      }

      const size_t remTs = (off < totalTs) ? (totalTs - off) : 0;
      if (remTs > 0) memmove(tsBuf, tsBuf + off, remTs);
      tsCarry = remTs;

      if (!paused) decodeAvailableAac(p);
    }
  }

cleanup:
  if (p.dec) AACFreeDecoder(p.dec);
  free(rtpBuf);
  free(tsBuf);
  free(p.aacBuf);
  free(p.pcmOut);
  free(p.monoBuf);
  free(p.out16k);
  close(mediaSock);

  if (s_mediaGen.load() == generation) {
    mediaActive.store(false, std::memory_order_release);
    lockState();
    snap.mediaActive = false;
    unlockState();
    if (shared::running.load()) {
      setPlayState(PlayState::Stopped);
      s_mediaRestartPending.store(true, std::memory_order_release);
    }
  }
  LOG_INF(TAG, "[MEDIA] media task exited (gen=%lu)", static_cast<unsigned long>(generation));
}

void mediaTaskEntry(void* arg) {
  auto* marg = static_cast<MediaArg*>(arg);
  if (marg) {
    mediaTaskBody(*marg);
    free(marg);
  }
  taskDoneAndDelete();
}

bool s_netStarted = false;
uint32_t s_lastRestartTryMs = 0;

void removeMdnsServices() {
  mdns_service_remove("_mi-connect", "_udp");
  mdns_service_remove("_lyra-mdns", "_udp");
  if (s_mdnsOwnedByUs) {
    mdns_free();
    s_mdnsOwnedByUs = false;
  } else {
    mdns_hostname_set("crosspoint");  // CrossMux default mDNS hostname
  }
}

}  // namespace

bool start() {
  if (s_netStarted) return true;
  if (!s_sendMutex) s_sendMutex = xSemaphoreCreateMutex();
  if (!s_sendMutex) return false;
  if (!s_encBuf) s_encBuf = static_cast<uint8_t*>(psramAlloc(kMaxPayload + 64));
  if (!s_envBuf) s_envBuf = static_cast<uint8_t*>(psramAlloc(2064));
  if (!s_encBuf || !s_envBuf) {
    LOG_ERR(TAG, "MiPlay TX buffer PSRAM alloc failed");
    return false;
  }
  for (auto& s : s_sessions) {
    if (!s.rxBuf) s.rxBuf = static_cast<uint8_t*>(psramAlloc(kRxCap));
    if (!s.rxBuf) {
      LOG_ERR(TAG, "MiPlay RX buffer PSRAM alloc failed");
      return false;
    }
    s.inUse = false;
    s.sock = -1;
    s.hasSessionKey = false;
    s.authenticated = false;
    s.rxUsed = 0;
  }

  s_activeSession = nullptr;
  s_rtspHostSaved[0] = '\0';
  s_rtspPortSaved = 0;
  s_mediaRestartPending.store(false);
  s_rtspActiveGen.store(0);
  s_mediaGen.fetch_add(1);
  s_lastRestartTryMs = 0;

  initIdentity();
  registerMdnsServices();

  if (!spawnTask(tcpListenerTaskEntry, "miplay_tcp", 6144, nullptr, 5, 1)) {
    removeMdnsServices();
    return false;
  }
  spawnTask(lanTaskEntry, "miplay_lan", 8192, nullptr, 3, 0);
  spawnTask(mdnsAnnounceTaskEntry, "mdns_ann", 6144, nullptr, 3, 0);
  if (!s_ctrlQueue) s_ctrlQueue = xQueueCreate(16, sizeof(CtrlCommand));
  if (s_ctrlQueue) {
    xQueueReset(s_ctrlQueue);
    spawnTask(ctrlTaskEntry, "miplay_ctrl", 6144, nullptr, 5, 1);
  }

  s_netStarted = true;
  LOG_INF(TAG, "MiPlay net stack started (TCP 8899 + mDNS + UDP 5355)");
  return true;
}

void stop() {
  shared::running.store(false, std::memory_order_release);
  if (s_ctrlQueue) xQueueReset(s_ctrlQueue);
  s_mediaGen.fetch_add(1, std::memory_order_acq_rel);
  s_mediaRestartPending.store(false, std::memory_order_release);
  audioPaused.store(false, std::memory_order_release);

  if (s_netStarted) {
    // Tasks own and close their own sockets; poll task count for up to 6 s.
    for (int i = 0; i < 60 && s_tasksAlive.load(std::memory_order_acquire) != 0; ++i) {
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (s_tasksAlive.load() != 0) {
      LOG_ERR(TAG, "MiPlay stop: %d tasks still exiting", s_tasksAlive.load());
    }
    removeMdnsServices();

    if (xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
      s_activeSession = nullptr;
      if (s_tasksAlive.load() == 0) {
        for (auto& s : s_sessions) {
          s.inUse = false;
          s.sock = -1;
          s.hasSessionKey = false;
          s.authenticated = false;
          s.rxUsed = 0;
        }
      }
      xSemaphoreGive(s_sendMutex);
    }
    s_netStarted = false;
  }
}

void loop() {
  if (!shared::running.load()) return;
  if (!s_mediaRestartPending.load()) return;
  const uint32_t now = millis();
  if (now - s_lastRestartTryMs < 4000) return;
  s_lastRestartTryMs = now;
  s_mediaRestartPending.store(false, std::memory_order_release);
  tryRestartRtsp("pending");
}

bool sendReceiverControl(const char* action, uint64_t value) {
  if (!action || !shared::running.load()) return false;
  uint8_t body[32];
  size_t o = 0;
  const char* key = nullptr;
  const bool isPause = strcmp(action, "pause") == 0;
  const bool isResume = strcmp(action, "resume") == 0 || strcmp(action, "play") == 0;
  if (isPause)
    key = "key-pause";
  else if (isResume)
    key = "key-resume";
  else if (strcmp(action, "seek") == 0) {
    body[o++] = 8;
    memcpy(body + o, "key-seek", 8);
    o += 8;
    body[o++] = 0x09;
    for (int i = 7; i >= 0; --i) body[o++] = static_cast<uint8_t>((value >> (i * 8)) & 0xFF);
  } else if (strcmp(action, "volume") == 0) {
    uint32_t percent = static_cast<uint32_t>(value > 100 ? 100 : value);
    body[o++] = 6;
    memcpy(body + o, "volume", 6);
    o += 6;
    body[o++] = 0x07;
    body[o++] = static_cast<uint8_t>((percent >> 24) & 0xFF);
    body[o++] = static_cast<uint8_t>((percent >> 16) & 0xFF);
    body[o++] = static_cast<uint8_t>((percent >> 8) & 0xFF);
    body[o++] = static_cast<uint8_t>(percent & 0xFF);
  } else if (strcmp(action, "next") == 0 || strcmp(action, "prev") == 0) {
    key = (strcmp(action, "next") == 0) ? "key-next" : "key-prev";
  } else {
    return false;
  }
  if (key) {
    const size_t klen = strlen(key);
    body[o++] = static_cast<uint8_t>(klen);
    memcpy(body + o, key, klen);
    o += klen;
    body[o++] = 0x00;
    body[o++] = 0x01;
  }

  if (!s_sendMutex) return false;
  if (!xSemaphoreTake(s_sendMutex, pdMS_TO_TICKS(2000))) return false;
  Session* target = nullptr;
  if (s_activeSession && s_activeSession->inUse && s_activeSession->hasSessionKey && s_activeSession->sock >= 0) {
    target = s_activeSession;
  } else {
    for (auto& s : s_sessions) {
      if (s.inUse && s.hasSessionKey && s.sock >= 0) {
        target = &s;
        break;
      }
    }
  }
  int ret = -1;
  if (target)
    ret = sendEncryptedLocked(target, kCmdNotify, nextNotifySeqLocked(target), body, static_cast<uint32_t>(o));
  xSemaphoreGive(s_sendMutex);
  return ret > 0;
}

void enqueueReceiverControl(const char* action, const uint64_t value) {
  if (!action || !shared::running.load() || !s_ctrlQueue || !s_netStarted) return;
  CtrlCommand cmd{};
  snprintf(cmd.action, sizeof(cmd.action), "%s", action);
  cmd.value = value;
  // Non-blocking: never stall the UI main loop on network send or mutex.
  xQueueSend(s_ctrlQueue, &cmd, 0);
}

}  // namespace miplay::net

#endif  // ESP_PLATFORM
