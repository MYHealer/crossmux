/*
 * airkan-sdk — keyCode → 动作映射 + 按键分发
 * SPDX-License-Identifier: Apache-2.0
 */
#include "airkan_keymap.h"
#include "airkan_priv.h"
#include "airkan_proto.h"

airkan_action_t airkan_keymap(int key_code)
{
    switch (key_code) {
        case AIRKAN_KEY_UP:        return AIRKAN_ACT_NEXT;
        case AIRKAN_KEY_DOWN:      return AIRKAN_ACT_PREV;
        case AIRKAN_KEY_LEFT:      return AIRKAN_ACT_SEEK_BACK;
        case AIRKAN_KEY_RIGHT:     return AIRKAN_ACT_SEEK_FWD;
        case AIRKAN_KEY_DPAD_CENTER:
        case AIRKAN_KEY_ENTER:     return AIRKAN_ACT_PLAYPAUSE;
        case AIRKAN_KEY_VOL_UP:    return AIRKAN_ACT_VOL_UP;
        case AIRKAN_KEY_VOL_DOWN:  return AIRKAN_ACT_VOL_DOWN;
        case AIRKAN_KEY_POWER:     return AIRKAN_ACT_POWER;
        default:                   return AIRKAN_ACT_RAW;
    }
}

/* 把解析出的按键帧分发给回调。仅按下(action=0)且 code=1 触发。
 * 每次先通知 reset_idle（遥控算用户在用）由宿主在事件里处理。 */
void airkan_dispatch_key(airkan_t *h, void *fd, const airkan_pkt_t *pkt)
{
    (void)fd;
    if (!h || !pkt) return;
    if (pkt->code != 1 || pkt->key_action != 0) return;  /* 仅按下 */
    if (pkt->key_code < 0) return;

    airkan_event_t ev;
    ev.key_code   = pkt->key_code;
    ev.key_action = pkt->key_action;
    ev.raw_frame  = pkt->frame;
    ev.raw_len    = pkt->frame_len;

    airkan_action_t act = airkan_keymap(pkt->key_code);
    ev.action = act;

    /* PLAYPAUSE 需要 300ms 消抖 + toggle 状态 */
    if (act == AIRKAN_ACT_PLAYPAUSE) {
        uint64_t now = airkan_now_ms(h);
        if (h->ok_last_ms >= 0 &&
            now - (uint64_t)h->ok_last_ms < (uint64_t)h->cfg.key_debounce_ms)
            return;  /* 消抖 */
        h->ok_is_playing = !h->ok_is_playing;
        /* 携 toggle 后的播放意图给宿主：1=现在应播放,0=应暂停 */
        ev.key_action = h->ok_is_playing;   /* 复用字段表达 toggle 结果 */
        h->ok_last_ms = (int64_t)now;
    } else if (act == AIRKAN_ACT_POWER) {
        /* POWER toggle 无消抖需求，或可复用；直接分发 */
    }

    /* 触发回调（先 raw 后语义） */
    if (h->cfg.cb.on_raw_key)
        h->cfg.cb.on_raw_key(h, &ev, h->cfg.cb.ctx);
    if (h->cfg.cb.on_key)
        h->cfg.cb.on_key(h, &ev, h->cfg.cb.ctx);
}