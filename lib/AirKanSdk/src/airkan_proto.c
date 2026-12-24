/*
 * airkan-sdk — 协议编解码
 *
 * 帧格式（逆向自 com.duokan.airkan.rc_sdk）：
 *   RCHeader: [type:1B][len:2B BE]
 *   type=2 心跳；type=4 按键；type=5 版本协商
 *   按键帧 = RCHeader + SendKeyHeader(7B) + TLV...
 *     SendKeyHeader: [code:1B][id:4B BE][data_len:2B BE]
 *     TLV: [subcode:1B][value] — subcode 7/8 是 8B(long)，其余 5B
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "airkan_proto.h"

/* 版本响应（设备 → 手机，9 字节）：
 * [0x05][0x00][0x06][0x02][0x01] + ver(4B BE)
 * code 必须=2(响应)否则手机按请求解析返回 null，握手永不完成。 */
void airkan_build_version_resp(uint8_t out[9], airkan_version_t ver)
{
    out[0] = 0x05;
    out[1] = 0x00;
    out[2] = 0x06;   /* 1(code) + 4(version TLV) + 1(subcode)? 实为 5 */
    out[3] = 0x02;   /* code=2 RESPONSE */
    out[4] = 0x01;   /* TLV subcode=1 → version */
    out[5] = (uint8_t)(ver >> 24);
    out[6] = (uint8_t)(ver >> 16);
    out[7] = (uint8_t)(ver >> 8);
    out[8] = (uint8_t)(ver);
}

/* 心跳帧：3 字节固定 {0x02,0x00,0x00}（与手机 j2.c f24858a 同款） */
void airkan_build_heartbeat(uint8_t out[3])
{
    out[0] = 0x02;
    out[1] = 0x00;
    out[2] = 0x00;
}

/* 解析一个完整的按键帧（type=4）。
 * 若有效 SD key 返回 frame kind=SD_KEY；TLV 的 action/keyCode 写入 out。
 * 返回 0 成功，<0 AIRKAN_ERR_PROTO。 */
int airkan_parse_key_frame(const uint8_t *buf, size_t len,
                           airkan_pkt_t *pkt)
{
    if (!buf || !pkt) return AIRKAN_ERR_PARAM;
    if (len < 10) return AIRKAN_ERR_PROTO;   /* RCHeader(3) + SendKeyHeader(7) */

    pkt->frame = buf;
    pkt->frame_len = (uint32_t)len;
    pkt->type = buf[0];
    pkt->code = buf[3];
    pkt->seq_id = ((uint32_t)buf[4] << 24) | (buf[5] << 16) |
                  (buf[6] << 8) | buf[7];
    pkt->data_len = (uint16_t)((buf[8] << 8) | buf[9]);
    pkt->key_code = -1;
    pkt->key_action = -1;

    /* 校验 data_len 不越界 */
    if (10u + pkt->data_len > len) return AIRKAN_ERR_PROTO;

    /* 解析 TLV：从 offset 10 起 */
    size_t off = 10;
    size_t end = 10 + pkt->data_len;
    while (off + 5 <= end) {
        uint8_t sc = buf[off];
        int v = (int)(((uint32_t)buf[off+1] << 24) | ((uint32_t)buf[off+2] << 16) |
                      ((uint32_t)buf[off+3] << 8) | (uint32_t)buf[off+4]);
        if (sc == 2) pkt->key_action = v;   /* action: 0=DOWN 1=UP */
        if (sc == 3) pkt->key_code  = v;    /* keyCode */
        off += (sc == 7 || sc == 8) ? 9 : 5;
    }
    return AIRKAN_OK;
}