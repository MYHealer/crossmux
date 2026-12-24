/*
 * airkan-sdk — 配置
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_CONFIG_H
#define AIRKAN_CONFIG_H

#include "airkan_types.h"
#include "airkan_event.h"
#include "airkan_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 版本上报阈值：> 0x01000000 手机才认为设备可遥控。
 * 低于则手机反复 getVersion 不推进到 requestAuth。 */
#define AIRKAN_VERSION_THRESHOLD  0x01000000u
#define AIRKAN_VERSION_DEFAULT    0x01000008u

#define AIRKAN_HTTP_PORT_DEFAULT  6095
#define AIRKAN_RC_PORT_DEFAULT    6091

typedef struct airkan_config {
    /* ── 标识（用于认证） ── */
    const char *device_id;    /* 设备 ID；requestAuth 时手机传来的原样回显 */
    const char *tv_id;        /* 稳定 TV 标识，认证上报。ESP 用 MAC 拼 "esp32tv..." */
    airkan_version_t version; /* 上报版本，默认 AIRKAN_VERSION_DEFAULT */

    /* ── 端口/网络 ── */
    uint16_t http_port;       /* 6095 */
    uint16_t rc_port;         /* 6091 */

    /* ── 行为 ── */
    uint16_t heartbeat_ms;    /* 主动喂心跳周期，默认 4000ms */
    uint16_t key_debounce_ms; /* OK 键消抖，默认 300ms */
    int32_t  seek_step_ms;    /* 左右键 seek 步进，默认 15000ms */

    /* ── 传输层 ── */
    const airkan_transport_t *transport;

    /* ── 回调 ── */
    airkan_callbacks_t cb;
} airkan_config_t;

/* 工厂默认值：返回填充好默认成员的配置。
 * device_id/tv_id/transport/country 需宿主进一步指定。 */
airkan_config_t airkan_config_default(void);

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_CONFIG_H */