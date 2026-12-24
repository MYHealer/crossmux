/*
 * airkan-sdk — 小米妙享/互联协议 设备端 SDK
 *
 * 让第三方设备（音箱/电视等）能被小米手机遥控。
 * 协议逆向自 com.duokan.airkan.rc_sdk + com.metv.airkan_sdk.security（clean-room）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_H
#define AIRKAN_H

#include "airkan_types.h"
#include "airkan_error.h"
#include "airkan_config.h"
#include "airkan_event.h"
#include "airkan_transport.h"
#include "airkan_keymap.h"
#include "airkan_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 创建 airkan 实例
 * @param cfg  配置（可空字段用 airkan_config_default 填充）
 * @return 不透明句柄，失败返回 NULL
 */
airkan_t *airkan_create(const airkan_config_t *cfg);

/**
 * @brief 启动协议服务（绑定 6095 HTTP + 6091 TCP）
 *
 * 不阻塞。绑定两个监听 socket 后返回。
 * 之后必须周期性调用 airkan_poll() 驱动（裸机）或由宿主 task 调
 * airkan_serve_http()/airkan_serve_rc()（ESP-IDF 多 task 模式）。
 *
 * @return AIRKAN_OK 或错误码
 */
airkan_err_t airkan_start(airkan_t *h);

/**
 * @brief 轮询驱动（裸机/单线程模式）
 * @param ms 单次轮询最长阻塞毫秒（用于 select 超时，从而驱动心跳）
 * @return AIRKAN_OK
 */
airkan_err_t airkan_poll(airkan_t *h, int ms);

/**
 * @brief 停止所有监听，断开当前遥控连接（幂等）
 */
airkan_err_t airkan_stop(airkan_t *h);

/**
 * @brief 销毁实例并释放资源（需先 airkan_stop）
 */
void airkan_destroy(airkan_t *h);

/**
 * @brief 当前是否处于"可遥控"状态（版本协商通过 + 连接建立）
 */
int airkan_is_controlable(const airkan_t *h);

/**
 * @brief 获取实例使用的 tv_id（认证时上报给手机）
 */
const char *airkan_get_tvid(const airkan_t *h);

/**
 * @brief 内部：当前毫秒时间戳（经 transport.now_ms）
 */
uint64_t airkan_now_ms(const airkan_t *h);

#ifdef AIRKAN_MANAGE_THREADS
/* 仅在宿主选择"SDK 自带线程"模式下可用：
 * airkan_run_http(h) / airkan_run_rc(h) 在各自 task 内阻塞服务。 */
#endif

/* 宿主多 task 模式入场点：各自在一个 task/线程内阻塞服务对应端口 */
airkan_err_t airkan_serve_http(airkan_t *h);  /* 阻塞：处理 6095 认证 */
airkan_err_t airkan_serve_rc(airkan_t *h);    /* 阻塞：处理 6091 遥控 */

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_H */