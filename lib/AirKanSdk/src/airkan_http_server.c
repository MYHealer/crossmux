/*
 * airkan-sdk — HTTP 认证服务（端口 6095）
 *
 * 端点（手机 → 设备）：
 *   /getInfo?action=getVersion     → {"status":0,...,"data":{"version":N}}
 *   /requestAuth?device_id=X...    → {"code":60000,"resp_data":{...public_key:""}}
 *   /cancelAuth                    → {"code":60000}
 *   /completeAuth                  → {"code":60000,"resp_data":{"tv_id":...}}
 *   其它（含 controller*）          → 404（明文不被拉入 RSA 的工程决策）
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "airkan_priv.h"
#include "airkan_log.h"
#include <string.h>

/* 从 query 串中取 name= 的值（到 & 或空格/回车为止）。空串返回 false。 */
static int airkan_query_value(const char *q, const char *name,
                              char *out, size_t out_sz)
{
    size_t nlen = strlen(name);
    const char *p = q;
    while ((p = strstr(p, name)) != NULL) {
        if (p == q || p[-1] == '?' || p[-1] == '&') {
            if (p[nlen] == '=') {
                const char *v = p + nlen + 1;
                const char *end = v;
                while (*end && *end != '&' && *end != ' ' &&
                       *end != '\r' && *end != '\n') end++;
                size_t vlen = (size_t)(end - v);
                if (vlen >= out_sz) vlen = out_sz - 1;
                memcpy(out, v, vlen);
                out[vlen] = '\0';
                return vlen > 0;
            }
        }
        p += nlen;
    }
    return 0;
}

/* 应答最小 HTTP/1.1 JSON */
static void http_reply_json(airkan_t *h, void *fd, const char *json)
{
    char resp[512];
    int body_len = (int)strlen(json);
    int n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: application/json; charset=utf-8\r\n"
                     "Content-Length: %d\r\n"
                     "Connection: close\r\n\r\n%s",
                     body_len, json);
    if (n > 0)
        h->tr->send(h->tr->user_ctx, fd, resp, (size_t)n);
}

static void http_reply_404(airkan_t *h, void *fd)
{
    static const char nf[] =
        "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    h->tr->send(h->tr->user_ctx, fd, nf, sizeof(nf) - 1);
}

/* 读取一次请求首行并处理。返回 AIRKAN_OK。 */
static void handle_http_conn(airkan_t *h, void *fd)
{
    char rx[768];
    if (!h->running) return;
    /* Bound idle-client wait so stop() is not delayed by a slow peer. */
    if (h->tr->wait_ready(h->tr->user_ctx, fd, 3000) != 1 || !h->running) return;
    int err = 0;
    int n = h->tr->recv(h->tr->user_ctx, fd, rx, sizeof(rx) - 1, &err);
    if (n <= 0) return;
    rx[n] = '\0';

    /* 提取请求行 "/path?query" */
    char path[384] = {0};
    char *nl = strchr(rx, '\n');
    int clen = nl ? (int)(nl - rx) : n;
    char *sp = strchr(rx, ' ');
    if (sp) {
        char *sp2 = strrchr(sp + 1, ' ');
        if (sp2) *sp2 = '\0';
        int len = (int)strlen(sp + 1);
        if (len >= (int)sizeof(path)) len = (int)sizeof(path) - 1;
        memcpy(path, sp + 1, (size_t)len);
        path[len] = '\0';
        /* 去尾部空格/回车 */
        while (len > 0 && (path[len-1] == ' ' || path[len-1] == '\r'))
            path[--len] = '\0';
    }
    (void)clen;

    char json[384];
    if (strstr(path, "/getInfo") && strstr(path, "getVersion")) {
        snprintf(json, sizeof(json),
                 "{\"status\":0,\"msg\":\"ok\",\"data\":{\"version\":%lu}}",
                 (unsigned long)h->cfg.version);
        http_reply_json(h, fd, json);
    } else if (strstr(path, "/requestAuth")) {
        char dev_id[64] = {0};
        char ver_code[16] = {0};
        if (!airkan_query_value(path, "device_id", dev_id, sizeof(dev_id)))
            dev_id[0] = '\0';
        if (!airkan_query_value(path, "version_code", ver_code, sizeof(ver_code)))
            strcpy(ver_code, "1");
        const char *tvid = h->cfg.tv_id ? h->cfg.tv_id : "";
        snprintf(json, sizeof(json),
                 "{\"code\":60000,\"msg\":\"ok\",\"resp_data\":{"
                 "\"device_id\":\"%s\","
                 "\"tv_id\":\"%s\","
                 "\"public_key\":\"\","
                 "\"verify_code_additional\":\"\","
                 "\"versionCode\":\"%s\"}}",
                 dev_id, tvid, ver_code);
        http_reply_json(h, fd, json);
        if (h->cfg.cb.on_status) h->cfg.cb.on_status(h, AIRKAN_STATUS_AUTH_OK, h->cfg.cb.ctx);
    } else if (strstr(path, "/cancelAuth")) {
        http_reply_json(h, fd, "{\"code\":60000,\"msg\":\"ok\"}");
    } else if (strstr(path, "/completeAuth")) {
        const char *tvid = h->cfg.tv_id ? h->cfg.tv_id : "";
        snprintf(json, sizeof(json),
                 "{\"code\":60000,\"msg\":\"ok\",\"resp_data\":{\"tv_id\":\"%s\"}}",
                 tvid);
        http_reply_json(h, fd, json);
    } else {
        http_reply_404(h, fd);
    }
}

/* 阻塞服务 6095（供 airkan_serve_http / 宿主 task 调用） */
void airkan_http_serve(airkan_t *h)
{
    if (!h || !h->tr->accept || !h->http_server) return;
    void *server = h->http_server;
    while (h->running) {
        int ready = h->tr->wait_ready(h->tr->user_ctx, server, 500);
        if (!h->running) break;
        if (ready < 0) break;
        if (ready == 0) continue;
        int err = 0;
        void *fd = h->tr->accept(h->tr->user_ctx, server, &err);
        if (!fd) {
            airkan_logv(h, AK_LOG_E, "http accept failed: %d", err);
            continue;
        }
        handle_http_conn(h, fd);
        h->tr->close(h->tr->user_ctx, fd);
    }
    if (server) h->tr->close(h->tr->user_ctx, server);
    if (h->http_server == server) h->http_server = NULL;
}