/*
 * airkan-sdk — 内部日志辅助
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_LOG_H
#define AIRKAN_LOG_H

#include <stdarg.h>
#include <stdio.h>
#include "airkan_priv.h"
#include "airkan_event.h"

/* 级别：与常见日志一致：5=DEBUG 4=INFO 3=WARN 2=ERR */
#define AK_LOG_D 5
#define AK_LOG_I 4
#define AK_LOG_W 3
#define AK_LOG_E 2

static inline void airkan_logv(airkan_t *h, int lvl, const char *fmt, ...)
{
    if (!h || !h->cfg.cb.log) return;
    va_list ap;
    va_start(ap, fmt);
    h->cfg.cb.log(lvl, fmt, ap, h->cfg.cb.ctx);
    va_end(ap);
}

#endif /* AIRKAN_LOG_H */