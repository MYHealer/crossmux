/*
 * airkan-sdk — 核心：实例生命周期 / 状态机 / 事件分发
 * SPDX-License-Identifier: Apache-2.0
 */
#include "airkan_priv.h"
#include "airkan_mem.h"
#include "airkan_log.h"
#include <string.h>

airkan_config_t airkan_config_default(void)
{
    airkan_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.device_id   = NULL;              /* 宿主须指定 */
    cfg.tv_id       = NULL;
    cfg.version     = AIRKAN_VERSION_DEFAULT;
    cfg.http_port   = AIRKAN_HTTP_PORT_DEFAULT;
    cfg.rc_port     = AIRKAN_RC_PORT_DEFAULT;
    cfg.heartbeat_ms    = 4000;
    cfg.key_debounce_ms = 300;
    cfg.seek_step_ms    = 15000;
    cfg.transport    = NULL;             /* 宿主须指定平台 transport */
    cfg.cb.ctx       = NULL;
    return cfg;
}

airkan_t *airkan_create(const airkan_config_t *cfg)
{
    if (!cfg || !cfg->transport) return NULL;
    airkan_t *h = (airkan_t *)airkan_malloc(sizeof(airkan_t));
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    h->cfg = *cfg;
    h->tr  = cfg->transport;
    h->running = false;
    h->rc_state = RC_STATE_IDLE;
    h->ok_last_ms = -1;
    airkan_ringbuf_init(&h->rb, h->rx_buf, AIRKAN_RX_BUF_SZ);
    return h;
}

uint64_t airkan_now_ms(const airkan_t *h)
{
    if (h && h->tr && h->tr->now_ms) return h->tr->now_ms(h->tr->user_ctx);
    return 0;
}

const char *airkan_get_tvid(const airkan_t *h)
{
    return h ? h->cfg.tv_id : NULL;
}

int airkan_is_controlable(const airkan_t *h)
{
    return h ? h->controllable : 0;
}

airkan_err_t airkan_start(airkan_t *h)
{
    if (!h || !h->tr || !h->tr->open_server) return AIRKAN_ERR_PARAM;
    if (h->running) return AIRKAN_OK;

    /* 绑定 6095 HTTP 认证 */
    h->http_server = h->tr->open_server(h->tr->user_ctx, NULL,
                                        h->cfg.http_port, 4);
    if (!h->http_server) {
        airkan_logv(h, AK_LOG_E, "bind http port %u failed", h->cfg.http_port);
        return AIRKAN_ERR_SOCKET;
    }
    /* 绑定 6091 TCP 遥控 */
    h->rc_listener = h->tr->open_server(h->tr->user_ctx, NULL,
                                        h->cfg.rc_port, 4);
    if (!h->rc_listener) {
        airkan_logv(h, AK_LOG_E, "bind rc port %u failed", h->cfg.rc_port);
        if (h->tr->close) h->tr->close(h->tr->user_ctx, h->http_server);
        h->http_server = NULL;
        return AIRKAN_ERR_SOCKET;
    }
    h->running = true;
    airkan_logv(h, AK_LOG_I, "listening %u(HTTP) + %u(RC)",
                h->cfg.http_port, h->cfg.rc_port);
    return AIRKAN_OK;
}

airkan_err_t airkan_stop(airkan_t *h)
{
    if (!h) return AIRKAN_ERR_PARAM;
    /* Cross-thread close of an fd is unsafe (double-close / fd reuse).
     * Only clear running; serve loops poll wait_ready(<=500ms) and close
     * their own listener / connection sockets on exit. */
    h->running = false;
    h->rc_state = RC_STATE_IDLE;
    h->controllable = false;
    return AIRKAN_OK;
}

void airkan_destroy(airkan_t *h)
{
    if (!h) return;
    if (h->running) airkan_stop(h);
    airkan_free(h);
}

/* ── 单线程轮询模式 ──
 * 简单方案：优先服务未建立连接的 RC listener；有活动连接则交给
 * airkan_rc_serve（阻塞）处理一轮。Http 在非阻塞下难单线程兼顾，
 * 故单线程模式以 RC 为主，HTTP 由宿主另行开 task 或仅首次触发。 */
airkan_err_t airkan_poll(airkan_t *h, int ms)
{
    (void)ms;
    if (!h || !h->running) return AIRKAN_ERR_PARAM;
    /* RC 无活动连接 → 阻塞等待手机连 6091 并处理完这一连接 */
    if (!h->rc_conn) {
        airkan_rc_serve(h);
    }
    return AIRKAN_OK;
}

/* ── 宿主多 task 模式入场点 ── */
airkan_err_t airkan_serve_http(airkan_t *h)
{
    if (!h) return AIRKAN_ERR_PARAM;
    airkan_http_serve(h);
    return AIRKAN_OK;
}

airkan_err_t airkan_serve_rc(airkan_t *h)
{
    if (!h) return AIRKAN_ERR_PARAM;
    if (!h->rc_listener) return AIRKAN_ERR_BUSY;
    airkan_rc_serve(h);
    return AIRKAN_OK;
}