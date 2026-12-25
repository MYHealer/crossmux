/*
 * airkan-sdk — Arduino-ESP32 (lwIP) transport port for CrossMux
 * SPDX-License-Identifier: Apache-2.0
 */
#include "airkan.h"
#include "airkan_transport.h"

#if defined(ESP_PLATFORM)

#include <errno.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <lwip/sockets.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace {
int toFd(void* fd) { return static_cast<int>(reinterpret_cast<intptr_t>(fd)); }

void* openServer(void*, const char*, uint16_t port, int backlog) {
  int s = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
  if (s < 0) return nullptr;
  int opt = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(s, reinterpret_cast<struct sockaddr*>(&a), sizeof(a)) < 0 || listen(s, backlog) < 0) {
    close(s);
    return nullptr;
  }
  return reinterpret_cast<void*>(static_cast<intptr_t>(s));
}

void* acceptConn(void*, void* serverFd, int* err) {
  struct sockaddr_in cli;
  socklen_t cl = sizeof(cli);
  int cs = accept(toFd(serverFd), reinterpret_cast<struct sockaddr*>(&cli), &cl);
  if (cs < 0) {
    if (err) *err = errno;
    return nullptr;
  }
  int nodelay = 1;
  setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
  struct timeval tv = {20, 0};
  setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  return reinterpret_cast<void*>(static_cast<intptr_t>(cs));
}

void closeFd(void*, void* fd) {
  if (fd) close(toFd(fd));
}

int sendBuf(void*, void* fd, const void* buf, size_t len) {
  return static_cast<int>(send(toFd(fd), buf, len, MSG_NOSIGNAL));
}

int recvBuf(void*, void* fd, void* buf, size_t cap, int* err) {
  int n = static_cast<int>(recv(toFd(fd), buf, cap, 0));
  if (n <= 0 && err) *err = errno;
  return n;
}

int waitReady(void*, void* fd, int timeoutMs) {
  if (!fd) return -1;
  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(toFd(fd), &rfds);
  struct timeval tv = {timeoutMs / 1000, (timeoutMs % 1000) * 1000};
  int r = select(toFd(fd) + 1, &rfds, nullptr, nullptr, &tv);
  if (r > 0) return 1;
  if (r == 0) return 0;
  return -1;
}

uint64_t nowMs(void*) { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }

const airkan_transport_t kEspTransport = {
    openServer, acceptConn, closeFd, sendBuf, recvBuf, waitReady, nowMs, nullptr,
};
}  // namespace

extern "C" const airkan_transport_t* airkan_transport_esp32(void) { return &kEspTransport; }

extern "C" void airkan_plat_esp32_make_tvid(char out[40], size_t cap) {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(out, cap, "esp32tv%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

#endif  // ESP_PLATFORM
