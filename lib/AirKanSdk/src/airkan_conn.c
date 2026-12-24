/*
 * airkan-sdk — 6091 TCP 遥控长连处理
 *
 * 手机认证成功后连 6091：
 *   1. 手机发版本包(type=5) → 回 code=2 版本响应
 *   2. 设备每 heartbeat_ms 主动发 {0x02,0x00,0x00}（防手机 -302 断连）
 *   3. 手机发按键帧(type=4) → 解析 TLV → keymap → 回调宿主
 *   4. 手机发心跳(type=2)，仅记录
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "airkan_priv.h"
#include "airkan_proto.h"
#include "airkan_log.h"

/* 处理单个 6091 连接，直到断开。 */
static void handle_rc_conn(airkan_t *h, void *fd)
{
    h->rc_conn = fd;
    h->rc_state = RC_STATE_HANDSHAKE;
    h->last_beat_ms = airkan_now_ms(h);
    h->controllable = false;

    uint8_t rbuf[AIRKAN_RX_BUF_SZ];
    airkan_ringbuf_t rb;
    airkan_ringbuf_init(&rb, rbuf, sizeof(rbuf));

    for (; h->running;) {
        /* 主动喂心跳 */
        uint64_t now = airkan_now_ms(h);
        if (now - h->last_beat_ms >= (uint64_t)h->cfg.heartbeat_ms) {
            uint8_t hb[3];
            airkan_build_heartbeat(hb);
            if (h->tr->send(h->tr->user_ctx, fd, hb, 3) < 0) break;
            h->last_beat_ms = now;
        }

        /* 等待可读（单次最多 500ms，保证停止时及时退出） */
        int wait_ms = h->cfg.heartbeat_ms > 500 ? 500 : h->cfg.heartbeat_ms;
        int ready = h->tr->wait_ready(h->tr->user_ctx, fd, wait_ms);
        if (ready <= 0) {
            if (ready == 0) continue;  /* 超时，回顶部喂心跳 */
            break;                     /* 错误 */
        }

        /* 读数据追加到缓冲 */
        uint32_t f = airkan_ringbuf_free(&rb);
        if (f == 0) break; /* 缓冲满 */
        int err = 0;
        int n = h->tr->recv(h->tr->user_ctx, fd, rbuf + rb.len, f, &err);
        if (n <= 0) {
            if (n == 0) break; /* 对端关闭 */
            airkan_logv(h, AK_LOG_W, "rc recv err=%d", err);
            break;
        }
        rb.len += (uint32_t)n;

        /* 逐条解析完整帧 */
        while (rb.len >= 3) {
            uint8_t type = rbuf[0];
            uint16_t mlen = (uint16_t)((rbuf[1] << 8) | rbuf[2]);
            uint32_t need = 3u + mlen;
            if (need > sizeof(rbuf)) {
                airkan_ringbuf_consume(&rb, rb.len);  /* 畸形长度，丢弃 */
                break;
            }
            if (rb.len < need) break;  /* 半包，等更多 */

            if (type == 5 && h->rc_state == RC_STATE_HANDSHAKE) {
                /* 版本协商：手机发 89B/8B，回 9B code=2 */
                uint8_t vr[9];
                airkan_build_version_resp(vr, h->cfg.version);
                h->tr->send(h->tr->user_ctx, fd, vr, 9);
                h->rc_state = RC_STATE_READY;
                h->controllable = true;
                airkan_logv(h, AK_LOG_I, "version handshake done, controllable");
                if (h->cfg.cb.on_status)
                    h->cfg.cb.on_status(h, AIRKAN_STATUS_UP, h->cfg.cb.ctx);
            } else if (type == 2) {
                /* 手机心跳，仅记录 */
            } else if (type == 4) {
                airkan_pkt_t pkt;
                if (airkan_parse_key_frame(rbuf, need, &pkt) == AIRKAN_OK) {
                    airkan_dispatch_key(h, fd, &pkt);
                }
            } else {
                airkan_logv(h, AK_LOG_W, "unknown type=%d len=%u", type, mlen);
            }

            airkan_ringbuf_consume(&rb, need);
        }
    }

    h->rc_conn = NULL;
    h->rc_state = RC_STATE_IDLE;
    h->controllable = false;
    if (h->cfg.cb.on_status)
        h->cfg.cb.on_status(h, AIRKAN_STATUS_DOWN, h->cfg.cb.ctx);
}

/* 阻塞服务 6091：等待手机接入并处理单连接。 */
void airkan_rc_serve(airkan_t *h)
{
    if (!h || !h->tr->accept || !h->rc_listener) return;
    void *server = h->rc_listener;
    while (h->running) {
        int ready = h->tr->wait_ready(h->tr->user_ctx, server, 500);
        if (!h->running) break;
        if (ready < 0) break;
        if (ready == 0) continue;
        int err = 0;
        void *fd = h->tr->accept(h->tr->user_ctx, server, &err);
        if (!fd) {
            airkan_logv(h, AK_LOG_E, "rc accept failed: %d", err);
            continue;
        }
        handle_rc_conn(h, fd);
        h->tr->close(h->tr->user_ctx, fd);
    }
    h->rc_conn = NULL;
    if (server) h->tr->close(h->tr->user_ctx, server);
    if (h->rc_listener == server) h->rc_listener = NULL;
}