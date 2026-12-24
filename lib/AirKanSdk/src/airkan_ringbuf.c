/*
 * airkan-sdk — 轻量字节缓冲（TCP 粘包/半包组帧）
 *
 * 采用线性 buffer + 消费前移（memmove）的简单实现：
 * 收包 append 到尾部，完整帧从前部取走并 memmove 剩余。可靠且无需复杂环指针。
 * 单生产者（recv 循环）/ 单消费者（解析循环）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "airkan_ringbuf.h"
#include <string.h>

void airkan_ringbuf_init(airkan_ringbuf_t *rb, uint8_t *buf, uint32_t cap)
{
    rb->buf = buf;
    rb->cap = cap;
    rb->len = 0;
}

uint32_t airkan_ringbuf_used(const airkan_ringbuf_t *rb)
{
    return rb->len;
}

uint32_t airkan_ringbuf_free(const airkan_ringbuf_t *rb)
{
    return rb->cap - rb->len;
}

/* 追加数据，返回实际追加字节数 */
uint32_t airkan_ringbuf_write(airkan_ringbuf_t *rb, const uint8_t *data, uint32_t len)
{
    uint32_t f = airkan_ringbuf_free(rb);
    if (f < len) len = f;
    if (len == 0) return 0;
    memcpy(rb->buf + rb->len, data, len);
    rb->len += len;
    return len;
}

/* 取出前 n 字节（已确认完整帧），并前移剩余 */
void airkan_ringbuf_consume(airkan_ringbuf_t *rb, uint32_t n)
{
    if (n > rb->len) n = rb->len;
    if (rb->len - n > 0)
        memmove(rb->buf, rb->buf + n, rb->len - n);
    rb->len -= n;
}