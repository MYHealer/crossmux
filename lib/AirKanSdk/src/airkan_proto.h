/*
 * airkan-sdk — 协议编解码内部接口
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_PROTO_H
#define AIRKAN_PROTO_H

#include "airkan_types.h"
#include "airkan_error.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 解析出的按键帧结构 */
typedef struct airkan_pkt {
    const uint8_t *frame;   /* 原文 */
    uint32_t frame_len;
    uint8_t  type;          /* RCHeader type */
    uint8_t  code;          /* SendKeyHeader code (1=request) */
    uint32_t seq_id;        /* 帧序号 */
    uint16_t data_len;      /* TLV 总长 */
    int      key_code;      /* TLV subcode=3 */
    int      key_action;    /* TLV subcode=2: 0=DOWN 1=UP */
} airkan_pkt_t;

void airkan_build_version_resp(uint8_t out[9], airkan_version_t ver);
void airkan_build_heartbeat(uint8_t out[3]);
int  airkan_parse_key_frame(const uint8_t *buf, size_t len, airkan_pkt_t *pkt);

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_PROTO_H */