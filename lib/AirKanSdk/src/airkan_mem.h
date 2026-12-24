/*
 * airkan-sdk — 内存钩子
 * 定义 AIRKAN_NO_STDLIB 后由宿主提供 airkan_malloc/airkan_free 弱符号。
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AIRKAN_MEM_H
#define AIRKAN_MEM_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef AIRKAN_NO_STDLIB
#include <stdlib.h>
#define airkan_malloc  malloc
#define airkan_free    free
#define airkan_realloc realloc
#else
/* 宿主必须实现这三个符号 */
extern void *airkan_malloc(size_t size);
extern void *airkan_realloc(void *ptr, size_t size);
extern void  airkan_free(void *ptr);
#endif

#ifdef __cplusplus
}
#endif

#endif /* AIRKAN_MEM_H */