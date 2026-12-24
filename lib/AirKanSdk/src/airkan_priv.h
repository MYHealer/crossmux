/*
 * airkan-sdk — 内部私有定义（对外不可见）
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_PRIV_H
#define AIRKAN_PRIV_H

#include "airkan.h"
#include "airkan_ringbuf.h"
#include <stdbool.h>

/* 接收缓冲大小：足够装 89B 版本包 / 按键帧 */
#define AIRKAN_RX_BUF_SZ  320

/* RC 连接状态 */
typedef enum airkan_rc_state {
    RC_STATE_IDLE,        /* 无连接 */
    RC_STATE_HANDSHAKE,   /* 已 accept，等版本协商 */
    RC_STATE_READY,       /* 版本协商完成，可遥控 */
} airkan_rc_state_t;

struct airkan {
    airkan_config_t cfg;

    /* 传输层 */
    const airkan_transport_t *tr;
    void *http_server;    /* 6095 监听 */
    void *rc_listener;    /* 6091 监听 */
    void *rc_conn;        /* 当前 6091 连接 */
    airkan_rc_state_t rc_state;
    volatile bool running;

    /* 心跳/消抖计时 */
    uint64_t last_beat_ms;
    int64_t  ok_last_ms;      /* OK 键消抖 */
    bool     ok_is_playing;   /* PLAYPAUSE toggle */

    /* 接收缓冲 */
    uint8_t rx_buf[AIRKAN_RX_BUF_SZ];
    airkan_ringbuf_t rb;

    /* 状态 */
    volatile bool controllable;
};

/* 内部服务函数（在 conn/http 模块实现） */
void airkan_rc_serve(airkan_t *h);    /* 阻塞处理 6091 */
void airkan_http_serve(airkan_t *h);  /* 阻塞处理 6095 */

#endif /* AIRKAN_PRIV_H */