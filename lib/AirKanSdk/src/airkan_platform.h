/*
 * airkan-sdk — 平台端口入口
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_PLATFORM_H
#define AIRKAN_PLATFORM_H

#include "airkan_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(AIRKAN_PORT_ESP32)
/* ESP-IDF 平台 transport（port/esp-idf/airkan_plat_esp32.c）
 * 用 MAC 派生稳定 tv_id 到 out（格式 esp32tv<12hex>）。 */
const airkan_transport_t* airkan_transport_esp32(void);
void airkan_plat_esp32_make_tvid(char out[40], size_t cap);
#endif

#if defined(AIRKAN_PORT_POSIX)
/* POSIX 平台 transport（port/posix/airkan_plat_posix.c）用于 host 测试 */
const airkan_transport_t* airkan_transport_posix(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_PLATFORM_H */