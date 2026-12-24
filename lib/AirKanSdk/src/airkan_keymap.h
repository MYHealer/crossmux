/*
 * airkan-sdk — keyCode → 动作映射
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_KEYMAP_H
#define AIRKAN_KEYMAP_H

#include "airkan_event.h"
#include "airkan_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Android KeyEvent 按键码 */
#define AIRKAN_KEY_UP       19
#define AIRKAN_KEY_DOWN     20
#define AIRKAN_KEY_LEFT     21
#define AIRKAN_KEY_RIGHT    22
#define AIRKAN_KEY_DPAD_CENTER 23
#define AIRKAN_KEY_VOL_UP   24
#define AIRKAN_KEY_VOL_DOWN 25
#define AIRKAN_KEY_POWER    26
#define AIRKAN_KEY_ENTER    66
#define AIRKAN_KEY_MENU     82

/* 把一个 keyCode 映射为语义动作；未映射返回 AIRKAN_ACT_RAW。 */
airkan_action_t airkan_keymap(int key_code);

/* 内部声明：解析后的按键帧 → 回调分发（含 OK 消抖 toggle） */
struct airkan;
struct airkan_pkt;
void airkan_dispatch_key(struct airkan *h, void *fd, const struct airkan_pkt *pkt);

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_KEYMAP_H */