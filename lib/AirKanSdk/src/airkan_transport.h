/*
 * airkan-sdk — 平台传输层抽象
 *
 * 通过一组函数指针隔离 FreeRTOS/lwip/esp_timer 等平台差异。
 * fd 统一用 void* 隐藏平台 socket 类型（ESP 是 int，PC 是 SOCKET，裸机自定义）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_TRANSPORT_H
#define AIRKAN_TRANSPORT_H

#include "airkan_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct airkan_transport {
    /* 打开 TCP 监听，返回可被 accept 的句柄（void*），返回 NULL 表示失败。
     * ip 可为 NULL（绑定 INADDR_ANY）。 */
    void *(*open_server)(void *ctx, const char *ip, uint16_t port, int backlog);

    /* 接受一个新连接（阻塞），返回连接句柄或用 *err 上报失败 */
    void *(*accept)(void *ctx, void *server_fd, int *err);

    /* 关闭句柄，释放资源 */
    void (*close)(void *ctx, void *fd);

    /* 发送 len 字节，返回实发字节数；<0 出错 */
    int (*send)(void *ctx, void *fd, const void *buf, size_t len);

    /* 接收，最大 cap 字节存入 buf；返回实收字节数；
     * 0 = 对端关闭；<0 错误（AIRKAN_ERR_TIMEOUT 可能是超时）。 */
    int (*recv)(void *ctx, void *fd, void *buf, size_t cap, int *err);

    /* 阻塞等待 fd 可读，最多 timeout_ms 毫秒。
     * 返回 1=可读，0=超时，<0 错误。这是唯一允许阻塞的点。 */
    int (*wait_ready)(void *ctx, void *fd, int timeout_ms);

    /* 当前毫秒时间戳（心跳/消抖计时）。 */
    uint64_t (*now_ms)(void *ctx);

    void *user_ctx;   /* 透传给上面每个 fn 的 ctx 可用此 */
} airkan_transport_t;

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_TRANSPORT_H */