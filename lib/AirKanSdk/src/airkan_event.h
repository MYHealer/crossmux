/*
 * airkan-sdk — 事件与回调
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_EVENT_H
#define AIRKAN_EVENT_H

#include "airkan_types.h"
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── keyCode → 语义动作（设备端收到按键后译出） ── */
typedef enum airkan_action {
    AIRKAN_ACT_NEXT,        /* 19  下一曲 */
    AIRKAN_ACT_PREV,        /* 20  上一曲 */
    AIRKAN_ACT_SEEK_FWD,    /* 21  快进（默认 +15s） */
    AIRKAN_ACT_SEEK_BACK,   /* 22  后退（默认 -15s） */
    AIRKAN_ACT_PLAYPAUSE,   /* 23/66 OK：300ms 消抖 toggle */
    AIRKAN_ACT_VOL_UP,      /* 24  音量 + */
    AIRKAN_ACT_VOL_DOWN,    /* 25  音量 - */
    AIRKAN_ACT_POWER,       /* 26  电源/待机 toggle */
    AIRKAN_ACT_RAW,         /* 未映射 → 携原始 keyCode */
} airkan_action_t;

/* ── 单个按键事件（回调触发） ── */
typedef struct airkan_event {
    airkan_action_t action;      /* 语义动作 */
    int  key_code;               /* 原始 Android keyCode */
    int  key_action;             /* 0=DOWN 1=UP */
    const uint8_t *raw_frame;    /* 原始帧（可选，审计用） */
    size_t raw_len;
} airkan_event_t;

/* ── 连接状态事件 ── */
typedef enum airkan_status {
    AIRKAN_STATUS_UP,        /* 可遥控：版本协商通过 + 连接建立 */
    AIRKAN_STATUS_DOWN,      /* 全断 */
    AIRKAN_STATUS_AUTH_OK,   /* 一次 requestAuth 认证成功 */
    AIRKAN_STATUS_HTTP_ERR,  /* 认证异常 */
} airkan_status_t;

/* ── 宿主回调集合 ── */
typedef struct airkan_callbacks {
    /* 必选：按键语义动作（在调用线程触发） */
    void (*on_key)(airkan_t *h, const airkan_event_t *ev, void *ctx);

    /* 可选：原始按键（含未映射 keyCode） */
    void (*on_raw_key)(airkan_t *h, const airkan_event_t *ev, void *ctx);

    /* 可选：连接状态变化 */
    void (*on_status)(airkan_t *h, airkan_status_t st, void *ctx);

    /* 可选：日志钩子（AIRKAN_NO_STDLIB 时宿主注入打印） */
    void (*log)(int level, const char *fmt, va_list ap, void *ctx);

    void *ctx;   /* 透传给所有回调 */
} airkan_callbacks_t;

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_EVENT_H */