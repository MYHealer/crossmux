#include "MiShare.h"

#if CROSSMUX_CAP_MISHARE && defined(ESP_PLATFORM)

// Ported from Kingtous/esp32-multidrop (src/mi_share.cpp, src/mi_share_files.cpp).
// Adaptations for CrossMux:
//   * Bluedroid BLEDevice/BLEScan -> NimBLE-Arduino 2.5.1 (NimBLEScanCallbacks)
//   * FsVolume/FsFile/StorageGuard -> HalStorage/HalFile/HalStorage::StorageLock
//   * showScreen/display.h          -> Logging.h (LOG_INF / LOG_ERR)
//   * Parallel progress task        -> inline progress POST on a second TLS connection
// The MiShare protocol constants, offer parser, AES hotspot password derivation and
// HTTPS API sequence are kept byte-for-byte compatible with the reference project.

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <HTTPClient.h>
#include <Logging.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include <NimBLEAdvertisedDevice.h>
#include <NimBLEAdvertising.h>
#include <NimBLEDevice.h>
#include <NimBLEScan.h>

#include <esp_system.h>
#include <esp_wifi.h>
#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/md5.h>

#include <freertos/queue.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#if defined(MBEDTLS_VERSION_MAJOR) && MBEDTLS_VERSION_MAJOR >= 3
#define MISHARE_MD5_STARTS mbedtls_md5_starts
#define MISHARE_MD5_UPDATE mbedtls_md5_update
#define MISHARE_MD5_FINISH mbedtls_md5_finish
#else
#define MISHARE_MD5_STARTS mbedtls_md5_starts_ret
#define MISHARE_MD5_UPDATE mbedtls_md5_update_ret
#define MISHARE_MD5_FINISH mbedtls_md5_finish_ret
#endif

namespace mishare {
namespace {

constexpr char kDeviceName[] = "MultiDrop";
constexpr uint16_t kCompanyId = 0x038f;
constexpr uint32_t kOfferLifetimeMs = 20000;
constexpr uint32_t kFileReadTimeoutMs = 12000;
constexpr uint32_t kProgressIntervalMs = 4000;
constexpr size_t kIoBufferSize = 4096;

uint16_t deviceId = 0;
bool initialized = false;
std::atomic<bool> discovering{false};
std::atomic<bool> receiving{false};

struct Offer {
  uint16_t sender = 0;
  uint16_t task = 0;
  uint8_t files = 0;
  uint8_t channel = 0;
  uint16_t nonce = 0;
  bool direct = false;
  uint8_t name[4] = {};
  uint8_t hostTail[2] = {};
  bool hasHost = false;
};

QueueHandle_t offers = nullptr;
Offer lastOffer{};
Offer triedOffer{};
bool pendingOffer = false;
uint32_t offerReceivedAt = 0;
uint32_t attemptedAt = 0;

uint16_t readLe(const uint8_t* data) {
  return uint16_t(data[0] | (uint16_t(data[1]) << 8));
}

// Format from Tandem's HyperOS PC-mode receiver (tandem/mtapc.py).
bool parseOffer(const uint8_t* data, size_t length, Offer& offer) {
  if (length < 8 || readLe(data) != kCompanyId || data[3] != 0x11 || data[4] != 0 ||
      data[5] != 0x11 || (data[6] != 0x12 && data[6] != 0x02)) {
    return false;
  }
  bool hasSender = false;
  bool addressedToUs = false;
  for (size_t pos = 7; pos < length;) {
    const uint8_t tag = data[pos++];
    const uint8_t type = tag & 0x0f;
    const size_t size = type <= 2 ? 0 : tag >> 4;
    if (size > length - pos) return false;
    const uint8_t* value = data + pos;
    if (type == 4 && size == 2) {
      offer.sender = readLe(value);
      hasSender = true;
    } else if (type == 8 && size >= 9 && (value[0] & 7) == 1) {
      addressedToUs = readLe(value + 3) == deviceId;
      offer.task = readLe(value + 5);
      offer.files = value[1];
      offer.channel = value[2];
      offer.nonce = readLe(value + 7);
      offer.direct = (value[0] & 0x10) != 0;
      memcpy(offer.name, value + 9, std::min(size - 9, sizeof(offer.name)));
    } else if (type == 15 && size == 2) {
      memcpy(offer.hostTail, value, sizeof(offer.hostTail));
      offer.hasHost = true;
    }
    pos += size;
  }
  return hasSender && addressedToUs && offer.files > 0;
}

class OfferCallbacks : public NimBLEScanCallbacks {
 public:
  void onResult(const NimBLEAdvertisedDevice* device) override {
    if (!device || !device->haveManufacturerData()) return;
    const std::string data = device->getManufacturerData();
    if (data.size() < 2 || readLe(reinterpret_cast<const uint8_t*>(data.data())) != kCompanyId) {
      return;
    }
    Offer offer{};
    if (parseOffer(reinterpret_cast<const uint8_t*>(data.data()), data.size(), offer) && offers) {
      xQueueSend(offers, &offer, 0);
    }
  }
};

OfferCallbacks scanCallbacks;

bool sameOffer(const Offer& a, const Offer& b) {
  return a.sender == b.sender && a.task == b.task && a.nonce == b.nonce;
}

NimBLEAdvertisementData buildDiscoveryAdvertisement() {
  constexpr uint8_t nameLength = sizeof(kDeviceName) - 1;
  const uint8_t header[] = {
      uint8_t(kCompanyId), uint8_t(kCompanyId >> 8),
      uint8_t(12 + nameLength), 0x11, 0, 0x11, 0x12,
      uint8_t((nameLength << 4) | 3),
  };
  const uint8_t capabilities[] = {
      0x24, uint8_t(deviceId), uint8_t(deviceId >> 8),
      // Keep bit 3 of the second capability byte clear to request a 2.4 GHz hotspot.
      0x38, 0x40, 0x04, 0x30,
  };
  uint8_t payload[sizeof(header) + nameLength + sizeof(capabilities)];
  memcpy(payload, header, sizeof(header));
  memcpy(payload + sizeof(header), kDeviceName, nameLength);
  memcpy(payload + sizeof(header) + nameLength, capabilities, sizeof(capabilities));

  NimBLEAdvertisementData adv;
  adv.setFlags(0x06);
  adv.setManufacturerData(std::string(reinterpret_cast<const char*>(payload), sizeof(payload)));
  return adv;
}

bool advertise(const NimBLEAdvertisementData& data) {
  auto* advertising = NimBLEDevice::getAdvertising();
  advertising->reset();
  advertising->setConnectableMode(BLE_GAP_CONN_MODE_NON);
  advertising->enableScanResponse(false);
  if (!advertising->setAdvertisementData(data) || !advertising->start()) {
    LOG_ERR("MISHARE", "BLE advertising failed to start");
    return false;
  }
  return true;
}

bool startDiscovery() {
  if (discovering.load() || receiving.load()) return true;
  if (!NimBLEDevice::isInitialized()) {
    NimBLEDevice::init(kDeviceName);
  }
  if (!NimBLEDevice::isInitialized()) {
    LOG_ERR("MISHARE", "BLE initialization failed");
    return false;
  }
  xQueueReset(offers);

  auto* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCallbacks, true);
  scan->setActiveScan(false);
  scan->setDuplicateFilter(0);
  if (!scan->start(0, true)) {
    LOG_ERR("MISHARE", "BLE scan failed to start");
    return false;
  }
  if (!advertise(buildDiscoveryAdvertisement())) {
    scan->stop();
    return false;
  }
  discovering.store(true);
  LOG_INF("MISHARE", "MultiDrop discovery active (deviceId=%04x)", unsigned(deviceId));
  return true;
}

void stopDiscovery() {
  if (NimBLEDevice::isInitialized()) {
    auto* advertising = NimBLEDevice::getAdvertising();
    if (advertising->isAdvertising()) advertising->stop();
    auto* scan = NimBLEDevice::getScan();
    if (scan->isScanning()) scan->stop();
  }
  discovering.store(false);
  pendingOffer = false;
}

String safeName(const char* name) {
  String result;
  for (size_t i = 0; name[i] && result.length() < 80; ++i) {
    const unsigned char c = name[i];
    result += (isalnum(c) || c == '.' || c == '-' || c == '_') ? char(c) : '_';
  }
  return result.length() ? result : String("file");
}

bool validId(const String& id) {
  if (!id.length() || id.length() > 64) return false;
  for (unsigned char c : id) {
    if (!isalnum(c) && c != '-' && c != '_' && c != '.') return false;
  }
  return true;
}

enum class GetResult { Ok, ConnectionFailed, ResponseFailed };

class Metadata : public Stream {
 public:
  String body;
  size_t write(uint8_t byte) override { return write(&byte, 1); }
  size_t write(const uint8_t* data, size_t size) override {
    if (size > 16384 - body.length()) return 0;
    return body.concat(reinterpret_cast<const char*>(data), size) ? size : 0;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
};

class PhoneApi {
 public:
  PhoneApi(IPAddress server, uint16_t receiver, uint16_t task)
      : query("?user=" + String(receiver) + "&task=" + String(task)) {
    setServer(server);
  }

  void setServer(IPAddress server) { base = "https://" + server.toString() + ":9999/api/1.0/"; }

  void closeConnection() { fileHttp.setReuse(false); }

  GetResult get(const char* endpoint, Stream& sink, const String& id = "",
                const uint64_t* expected = nullptr) {
    const auto result = getOnce(endpoint, sink, id, expected);
    if (expected && result == GetResult::ConnectionFailed) {
      // A stale keep-alive socket can close between fileinfo and file.
      LOG_INF("MISHARE", "reopening HTTPS connection before retrying file");
      fileTls.stop();
      delay(200);
      return getOnce(endpoint, sink, id, expected);
    }
    return result;
  }

  bool post(const char* endpoint, JsonDocument& data, Stream* response = nullptr) {
    return postOn(progressTls, progressHttp, endpoint, data, response);
  }

  void nextTask(uint16_t receiver, uint32_t task) {
    query = "?user=" + String(receiver) + "&task=" + String(task);
  }

 private:
  GetResult getOnce(const char* endpoint, Stream& sink, const String& id,
                    const uint64_t* expected) {
    if (!open(fileTls, fileHttp, endpoint, id, true)) return GetResult::ResponseFailed;
    fileHttp.addHeader("Accept", "application/json");
    const char* headers[] = {"Transfer-Encoding"};
    if (expected) fileHttp.collectHeaders(headers, 1);
    const int status = fileHttp.GET();
    if (status != HTTP_CODE_OK) {
      logStatus("GET", endpoint, status, fileTls);
      closeConnection();
      return (status == HTTPC_ERROR_CONNECTION_REFUSED ||
              status == HTTPC_ERROR_SEND_HEADER_FAILED ||
              status == HTTPC_ERROR_CONNECTION_LOST ||
              status == HTTPC_ERROR_NO_HTTP_SERVER)
                 ? GetResult::ConnectionFailed
                 : GetResult::ResponseFailed;
    }
    if (expected) {
      const int declared = fileHttp.getSize();
      if (declared >= 0 && uint64_t(declared) != *expected) {
        LOG_ERR("MISHARE", "phone reported conflicting file sizes");
        closeConnection();
        return GetResult::ResponseFailed;
      }
      const String encoding = fileHttp.header("Transfer-Encoding");
      if (declared >= 0 && (encoding.isEmpty() || encoding.equalsIgnoreCase("identity"))) {
        return readFileBody(fileTls, sink, uint64_t(declared));
      }
    }
    const int written = fileHttp.writeToStream(&sink);
    if (written < 0) {
      LOG_ERR("MISHARE", "%s body failed (%d)", endpoint, written);
      closeConnection();
      return GetResult::ResponseFailed;
    }
    return GetResult::Ok;
  }

  GetResult readFileBody(WiFiClientSecure& tls, Stream& sink, uint64_t remaining) {
    uint32_t lastData = millis();
    while (remaining) {
      const size_t requested = std::min<uint64_t>(remaining, sizeof(fileReadBuffer));
      const int bytes = tls.read(fileReadBuffer, requested);
      if (bytes > 0) {
        if (sink.write(fileReadBuffer, bytes) != size_t(bytes)) {
          closeConnection();
          return GetResult::ResponseFailed;
        }
        remaining -= bytes;
        lastData = millis();
      } else if (!tls.connected() || millis() - lastData >= kFileReadTimeoutMs) {
        LOG_ERR("MISHARE", "TLS body ended early (%llu bytes still expected)",
                static_cast<unsigned long long>(remaining));
        closeConnection();
        return GetResult::ResponseFailed;
      } else {
        delay(1);
      }
    }
    return GetResult::Ok;
  }

  bool postOn(WiFiClientSecure& tls, HTTPClient& http, const char* endpoint,
              JsonDocument& data, Stream* response) {
    if (!open(tls, http, endpoint, "", true)) return false;
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Accept", "application/json");
    String body;
    serializeJson(data, body);
    const int status = http.POST(body);
    logStatus("POST", endpoint, status, tls);
    if (status < 200 || status >= 300) {
      http.setReuse(false);
      return false;
    }
    Metadata ignored;
    if (http.writeToStream(response ? response : &ignored) < 0) {
      http.setReuse(false);
      return false;
    }
    return true;
  }

  bool open(WiFiClientSecure& tls, HTTPClient& http, const char* endpoint,
            const String& id, bool reuse) {
    // HyperOS serves a self-signed certificate on its temporary hotspot.
    tls.setInsecure();
    tls.setHandshakeTimeout(8);
    http.setConnectTimeout(5000);
    http.setTimeout(kFileReadTimeoutMs);
    http.setReuse(reuse);
    const String url = base + endpoint + query + (id.length() ? "&id=" + id : "");
    return http.begin(tls, url.c_str());
  }

  void logStatus(const char* method, const char* endpoint, int status,
                 WiFiClientSecure& tls) {
    LOG_INF("MISHARE", "%s %s -> HTTP %d", method, endpoint, status);
    if (status < 0) {
      char error[128] = {};
      const int code = tls.lastError(error, sizeof(error));
      LOG_ERR("MISHARE", "%s; TLS %d %s", HTTPClient::errorToString(status).c_str(), code, error);
    }
  }

  String base;
  String query;
  WiFiClientSecure fileTls;
  HTTPClient fileHttp;
  WiFiClientSecure progressTls;
  HTTPClient progressHttp;
  uint8_t fileReadBuffer[kIoBufferSize];
};

class Download : public Stream {
 public:
  Download(PhoneApi& api, JsonDocument& report, HalFile& file, uint64_t expected)
      : api(api), report(report), file(file), expected(expected) {
    mbedtls_md5_init(&md5);
    MISHARE_MD5_STARTS(&md5);
  }
  ~Download() override { mbedtls_md5_free(&md5); }

  size_t write(uint8_t byte) override { return write(&byte, 1); }
  size_t write(const uint8_t* data, size_t size) override {
    if (failed) return 0;
    if (size > expected - received) {
      LOG_ERR("MISHARE", "file exceeded metadata size at %llu bytes",
              static_cast<unsigned long long>(received));
      failed = true;
      return false;
    }
    for (size_t copied = 0; copied < size;) {
      const size_t count = std::min(size - copied, sizeof(buffer) - buffered);
      memcpy(buffer + buffered, data + copied, count);
      buffered += count;
      copied += count;
      if (buffered == sizeof(buffer) && !flushBuffer()) return 0;
    }
    MISHARE_MD5_UPDATE(&md5, data, size);
    received += size;
    reportProgress();
    return size;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}

  bool finish(char (&hex)[33]) {
    if (failed || received != expected || !flushBuffer()) return false;
    bool synced;
    {
      HalStorage::StorageLock lock;
      synced = file.close();
    }
    if (!synced) {
      LOG_ERR("MISHARE", "microSD sync failed");
      return false;
    }
    uint8_t bytes[16];
    MISHARE_MD5_FINISH(&md5, bytes);
    for (size_t i = 0; i < sizeof(bytes); ++i) {
      snprintf(hex + 2 * i, 3, "%02x", unsigned(bytes[i]));
    }
    return true;
  }

 private:
  bool flushBuffer() {
    if (!buffered) return true;
    size_t written;
    {
      HalStorage::StorageLock lock;
      written = file.write(buffer, buffered);
    }
    if (written != buffered) {
      LOG_ERR("MISHARE", "microSD write failed at %llu bytes, wrote %u/%u",
              static_cast<unsigned long long>(received), unsigned(written), unsigned(buffered));
      failed = true;
      return false;
    }
    buffered = 0;
    return true;
  }

  void reportProgress() {
    if (millis() - lastReport < kProgressIntervalMs) return;
    lastReport = millis();
    report["data"]["code"] = 4;
    report["data"]["cur"] = received;
    report["data"]["total"] = expected;
    api.post("report", report);
  }

  PhoneApi& api;
  JsonDocument& report;
  HalFile& file;
  uint64_t expected;
  uint64_t received = 0;
  size_t buffered = 0;
  uint32_t lastReport = millis();
  bool failed = false;
  mbedtls_md5_context md5;
  uint8_t buffer[kIoBufferSize];
};

bool saveFile(PhoneApi& api, JsonObjectConst info) {
  const String id = info["id"].as<String>();
  if (!validId(id) || !info["size"].is<uint64_t>()) {
    LOG_ERR("MISHARE", "file metadata has invalid id or size");
    return false;
  }
  const uint64_t size = info["size"].as<uint64_t>();
  const String name = safeName(info["name"] | "file");
  char prefix[9];
  snprintf(prefix, sizeof(prefix), "%08lx", static_cast<unsigned long>(esp_random()));
  // Save directly to the SD root so the book shows up in Browse Files / Library
  // like a web-uploaded book. Only fall back to a prefixed name on collision.
  String stem = String("/") + name;
  const String temporary = String("/.mishare-rx-") + prefix;
  {
    HalStorage::StorageLock lock;
    if (Storage.exists(stem.c_str())) stem = String("/") + prefix + '_' + name;
  }

  JsonDocument report;
  report["status"] = 0;
  report["data"]["code"] = 3;
  report["data"]["id"] = id;
  report["data"]["dstname"] = name;
  report["data"]["dstpath"] = "/";
  api.post("report", report);

  HalFile file;
  {
    HalStorage::StorageLock lock;
    if (!Storage.openFileForWrite("MISHARE", temporary.c_str(), file)) {
      LOG_ERR("MISHARE", "cannot create temporary file on microSD");
      return false;
    }
  }
  LOG_INF("MISHARE", "receiving %s (%llu bytes)", name.c_str(),
          static_cast<unsigned long long>(size));

  char digest[33] = {};
  bool received;
  {
    Download download(api, report, file, size);
    const auto result = api.get("file", download, id, &size);
    received = result == GetResult::Ok && download.finish(digest);
  }
  const char* expectedMd5 = info["md5"] | "";
  bool saved;
  {
    HalStorage::StorageLock lock;
    saved = received && !Storage.exists(stem.c_str()) && Storage.rename(temporary.c_str(), stem.c_str());
    if (!saved) Storage.remove(temporary.c_str());
  }
  if (!saved || (*expectedMd5 && strcasecmp(expectedMd5, digest))) {
    LOG_ERR("MISHARE", "file download, checksum or final save failed");
    return false;
  }

  report["data"]["code"] = 4;
  report["data"]["cur"] = size;
  report["data"]["total"] = size;
  api.post("report", report);
  report["data"].remove("cur");
  report["data"].remove("total");
  report["data"]["code"] = 5;
  report["data"]["md5"] = digest;
  report["data"]["dstpath"] = stem;
  LOG_INF("MISHARE", "saved %s, %llu bytes", stem.c_str(),
          static_cast<unsigned long long>(size));
  return api.post("fileverify", report);
}

bool pullMiShareFiles(IPAddress server, IPAddress alternate, uint16_t receiver, uint16_t task) {
  PhoneApi api(server, receiver, task);
  for (unsigned batch = 0; batch < 16; ++batch) {
    Metadata metadata;
    JsonDocument info;
    auto fetched = api.get("fileinfo", metadata);
    if (batch == 0 && fetched == GetResult::ConnectionFailed &&
        alternate != IPAddress() && alternate != server) {
      LOG_INF("MISHARE", "retry fileinfo at advertised HTTPS host %s:9999",
              alternate.toString().c_str());
      api.setServer(alternate);
      fetched = api.get("fileinfo", metadata);
    }
    if (fetched != GetResult::Ok) return false;
    if (deserializeJson(info, metadata.body)) {
      LOG_ERR("MISHARE", "fileinfo JSON failed");
      return false;
    }
    if ((info["status"] | 0) != 0) return false;
    const auto files = info["data"].as<JsonArrayConst>();
    if (!files.size()) {
      LOG_ERR("MISHARE", "phone returned no file metadata");
      return false;
    }
    for (JsonObjectConst file : files) {
      if (!saveFile(api, file)) return false;
    }

    JsonDocument done;
    done["status"] = 0;
    done["data"].to<JsonObject>();
    Metadata response;
    if (!api.post("taskcomplete", done, &response)) return false;
    if (response.body.isEmpty()) return true;
    JsonDocument result;
    if (deserializeJson(result, response.body)) return false;
    const String next = result["data"]["nexttaskid"].as<String>();
    if (!next.length() || next == "null" || next == "0") return true;
    if (!validId(next) || next.length() > 10 || next.indexOf('.') >= 0 ||
        strspn(next.c_str(), "0123456789") != next.length()) {
      return false;
    }
    api.nextTask(receiver, strtoul(next.c_str(), nullptr, 10));
  }
  return false;
}

bool deriveHotspotPassword(const Offer& offer, char (&password)[9]) {
  const uint8_t key[] = {0x15, 0xc8, 0x76, 0x1d, 0x9e, 0x36, 0x45, 0x6b,
                         0x9a, 0xf3, 0x5e, 0x1d, 0x08, 0x46, 0x65, 0xa5};
  uint8_t iv[] = {0x02, 0x05, 0x0b, 0x11, 0x17, 0x1f, 0x29, 0x2f,
                  0x3b, 0x43, 0x49, 0x53, 0x61, 0x67, 0x6d, 0x7f};
  uint8_t block[16] = {uint8_t(offer.sender), uint8_t(offer.sender >> 8),
                       uint8_t(offer.nonce), uint8_t(offer.nonce >> 8)};
  if (!offer.direct) memcpy(block + 4, offer.name, sizeof(offer.name));
  memset(block + 8, 8, 8);
  uint8_t encrypted[16];
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  int rc = mbedtls_aes_setkey_enc(&aes, key, 128);
  if (rc == 0) rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, sizeof(block), iv, block, encrypted);
  mbedtls_aes_free(&aes);
  if (rc != 0) return false;

  uint8_t b64[25] = {};
  size_t outputSize = 0;
  if (mbedtls_base64_encode(b64, sizeof(b64), &outputSize, encrypted, sizeof(encrypted)) != 0) {
    return false;
  }
  memcpy(password, b64, 8);
  password[8] = 0;
  return true;
}

void receiveTask(void*) {
  const Offer offer = lastOffer;
  triedOffer = offer;
  attemptedAt = millis();
  stopDiscovery();

  const uint8_t response[] = {
      uint8_t(kCompanyId), uint8_t(kCompanyId >> 8),
      0x0d, 0x11, 0, 0x11, 0x12, 0x24, uint8_t(deviceId), uint8_t(deviceId >> 8),
      0x78, 0x13, uint8_t(offer.sender), uint8_t(offer.sender >> 8),
      uint8_t(offer.task), uint8_t(offer.task >> 8),
  };
  NimBLEAdvertisementData acceptAdv;
  acceptAdv.setFlags(0x06);
  acceptAdv.setManufacturerData(
      std::string(reinterpret_cast<const char*>(response), sizeof(response)));
  if (!advertise(acceptAdv)) {
    LOG_ERR("MISHARE", "cannot accept offer");
    receiving.store(false);
    startDiscovery();
    vTaskDelete(nullptr);
    return;
  }
  LOG_INF("MISHARE", "accepted task %04x; waiting for hotspot", unsigned(offer.task));

  char password[9];
  if (!deriveHotspotPassword(offer, password)) {
    LOG_ERR("MISHARE", "hotspot password derivation failed");
    stopDiscovery();
    receiving.store(false);
    startDiscovery();
    vTaskDelete(nullptr);
    return;
  }
  char ssid[24];
  snprintf(ssid, sizeof(ssid), offer.direct ? "DIRECT-%04x" : "ap_mishare_%04x",
           unsigned(offer.sender));
  LOG_INF("MISHARE", "target SSID \"%s\", channel hint %u", ssid, unsigned(offer.channel));

  // Give the sender time to receive the acceptance and bring up its temporary AP.
  delay(1500);
  stopDiscovery();

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  esp_wifi_set_ps(WIFI_PS_NONE);

  bool apSeen = false;
  int apChannel = offer.channel;
  auto scanForPhone = [&](const char* target) {
    const int count = WiFi.scanNetworks(false, true, false, 150, 0, target);
    for (int i = 0; i < count && i <= UINT8_MAX; ++i) {
      if (WiFi.SSID(i) == ssid) {
        apSeen = true;
        apChannel = WiFi.channel(i);
        LOG_INF("MISHARE", "phone AP ch=%d RSSI=%d", apChannel, int(WiFi.RSSI(i)));
        break;
      }
    }
    WiFi.scanDelete();
  };
  scanForPhone(nullptr);
  if (!apSeen) scanForPhone(ssid);
  if (offer.channel > 14) {
    LOG_ERR("MISHARE", "WARNING offer reports a 5 GHz channel; ESP32-S3 is 2.4 GHz only");
  }

  const uint32_t started = millis();
  uint32_t lastAttempt = started;
  uint8_t attempt = 0;
  while (WiFi.status() != WL_CONNECTED && millis() - started < 30000) {
    const uint32_t now = millis();
    if (attempt == 0 || now - lastAttempt >= 10000) {
      const int channel = attempt == 0 && apChannel > 0 && apChannel <= 14 ? apChannel : 0;
      LOG_INF("MISHARE", "connecting attempt %u, channel %d", unsigned(attempt + 1), channel);
      if (!WiFi.STA.connect(ssid, password, channel, nullptr, false) || esp_wifi_connect() != ESP_OK) {
        LOG_ERR("MISHARE", "Wi-Fi STA configuration failed");
      }
      ++attempt;
      lastAttempt = now;
    }
    delay(100);
  }

  if (WiFi.status() == WL_CONNECTED) {
    const IPAddress local = WiFi.localIP();
    const IPAddress gateway = WiFi.gatewayIP();
    IPAddress server = gateway;
    IPAddress alternate;
    if (offer.hasHost && (offer.hostTail[0] || offer.hostTail[1])) {
      const IPAddress advertised(local[0], local[1], offer.hostTail[0], offer.hostTail[1]);
      const uint32_t mask = WiFi.subnetMask();
      if (advertised != local && (uint32_t(advertised) & mask) == (uint32_t(local) & mask)) {
        server = advertised;
        alternate = gateway;
      } else {
        alternate = IPAddress(192, 168, offer.hostTail[0], offer.hostTail[1]);
      }
    }
    LOG_INF("MISHARE", "joined %s, ip=%s gw=%s; HTTPS server %s:9999",
            ssid, local.toString().c_str(), gateway.toString().c_str(),
            server.toString().c_str());
    const bool success = pullMiShareFiles(server, alternate, deviceId, offer.task);
    LOG_INF("MISHARE", "transfer %s", success ? "complete" : "failed");
  } else {
    LOG_ERR("MISHARE", "hotspot connection failed (%s)", ssid);
  }

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  receiving.store(false);
  startDiscovery();
  vTaskDelete(nullptr);
}

}  // namespace

void begin() {
  if (initialized) return;
  offers = xQueueCreate(8, sizeof(Offer));
  if (!offers) {
    LOG_ERR("MISHARE", "cannot allocate offer queue");
    return;
  }
  deviceId = 1 + esp_random() % 65535;
  initialized = true;
}

bool start() {
  if (!initialized) begin();
  if (!offers || receiving.load()) return false;
  return startDiscovery();
}

void stop() {
  stopDiscovery();
}

bool active() {
  return discovering.load() || receiving.load();
}

void loop() {
  if (!initialized || !discovering.load() || receiving.load()) return;
  const uint32_t now = millis();
  if (pendingOffer && now - offerReceivedAt >= kOfferLifetimeMs) {
    pendingOffer = false;
    LOG_INF("MISHARE", "offer expired; send it again");
  }
  Offer offer;
  while (xQueueReceive(offers, &offer, 0) == pdTRUE) {
    if ((pendingOffer && sameOffer(offer, lastOffer)) ||
        (attemptedAt && now - attemptedAt < 60000 && sameOffer(offer, triedOffer))) {
      continue;
    }
    LOG_INF("MISHARE", "offer: sender=%04x task=%04x files=%u nonce=%04x channel=%u direct=%u",
            unsigned(offer.sender), unsigned(offer.task), unsigned(offer.files),
            unsigned(offer.nonce), unsigned(offer.channel), int(offer.direct));
    lastOffer = offer;
    offerReceivedAt = now;
    pendingOffer = true;

    if (Storage.ready() && Storage.usbDriveState() != UsbDriveState::Connected &&
        xTaskCreate(receiveTask, "mishare-rx", 8192, nullptr, tskIDLE_PRIORITY + 1, nullptr) == pdPASS) {
      receiving.store(true);
      pendingOffer = false;
    } else {
      LOG_ERR("MISHARE", "cannot start receiver (SD/USB busy or OOM)");
    }
    break;
  }
}

}  // namespace mishare

#elif CROSSMUX_CAP_MISHARE
// Native desktop simulator: BLE/Wi-Fi/HTTPS receiver is unavailable, so the
// capability flag still compiles the UI entry while the radio is a no-op.
namespace mishare {
void begin() {}
bool start() { return false; }
void stop() {}
bool active() { return false; }
void loop() {}
}  // namespace mishare
#endif  // CROSSMUX_CAP_MISHARE
