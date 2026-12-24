/*
 * airkan-sdk — 错误码
 * 全部为负值，0 表示成功。
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_ERROR_H
#define AIRKAN_ERROR_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum airkan_err {
    AIRKAN_OK           = 0,    /* 成功 */
    AIRKAN_ERR_PARAM    = -1,   /* 空配置/非法参数/非法端口 */
    AIRKAN_ERR_NOMEM    = -2,   /* 内存不足 */
    AIRKAN_ERR_BUSY     = -3,   /* 已启动 / 单连接被占 */
    AIRKAN_ERR_TIMEOUT  = -4,   /* select/recv 超时（非致命，可重试） */
    AIRKAN_ERR_PROTO    = -5,   /* 帧头/TLV 畸形或超长 */
    AIRKAN_ERR_SOCKET   = -6,   /* open/bind/listen/accept/send/recv 失败 */
    AIRKAN_ERR_NOT_CTRL  = -7,  /* version <= 0x01000000，不可遥控 */
    AIRKAN_ERR_CLOSED   = -8,   /* 对端关闭 */
} airkan_err_t;

/* 便捷判断：负值即错误 */
#define AIRKAN_IS_ERR(e) ((e) < 0)

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_ERROR_H */