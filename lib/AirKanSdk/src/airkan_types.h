/*
 * airkan-sdk — 基础类型
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_TYPES_H
#define AIRKAN_TYPES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 不透明句柄 */
typedef struct airkan airkan_t;

/* 版本号，如 0x01000008 */
typedef uint32_t airkan_version_t;

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_TYPES_H */