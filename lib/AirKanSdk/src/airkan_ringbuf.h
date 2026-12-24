/*
 * airkan-sdk — 轻量字节缓冲
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_RINGBUF_H
#define AIRKAN_RINGBUF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct airkan_ringbuf {
    uint8_t *buf;
    uint32_t cap;
    uint32_t len;
} airkan_ringbuf_t;

void airkan_ringbuf_init(airkan_ringbuf_t *rb, uint8_t *buf, uint32_t cap);
uint32_t airkan_ringbuf_used(const airkan_ringbuf_t *rb);
uint32_t airkan_ringbuf_free(const airkan_ringbuf_t *rb);
uint32_t airkan_ringbuf_write(airkan_ringbuf_t *rb, const uint8_t *data, uint32_t len);
void airkan_ringbuf_consume(airkan_ringbuf_t *rb, uint32_t n);

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_RINGBUF_H */