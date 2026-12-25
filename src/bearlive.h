/*
 * BearWeb Live SDK — 实时检索内核公开接口
 * Copyright (c) 2026 BearSearch
 * SPDX-License-Identifier: MIT
 * 完整许可见随包 LICENSE；可自由使用、修改、合并、再分发。
 */
/* BearWeb Live —— 实时检索（不依赖本地索引）
 *
 * 并发拉取各站 RSS/Atom，当场匹配关键词、排名、出结果。
 * 同一份代码有两个出口：
 *   1) 可执行文件里的 `bearweb live` 子命令；
 *   2) libbearlive.so，给别的程序（Python ctypes、Android JNI、命令行工具）直接调。
 */
#ifndef BEARLIVE_H
#define BEARLIVE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char title[256];
    char url[768];
    char site[64];
    char date[16];
    char snippet[640];
    int  score;
} BLRItem;

typedef struct {
    int   n;            /* items 里有效条数 */
    int   matched;      /* 得分 >= 0 的候选命中数（含重复与被 limit 截掉的） */
    int   feeds;        /* 抓了几个源 */
    int   docs;         /* 收到多少条条目 */
    int   feeds_ok;     /* 成功的源 */
    long  feed_ms;      /* 抓源耗时 */
    long  ms;           /* 总耗时 */
    BLRItem *items;
} BLResult;

/* 检索；limit 最多几条，fetch_n 为前 N 条补抓正文（0 = 不抓）。
 * 返回 0 成功。调用方负责 bear_live_free()。 */
int  bear_live_search(const char *query, int limit, int fetch_n, BLResult *out);
void bear_live_free(BLResult *r);

/* 返回库版本字符串，不发任何请求 */
const char *bear_live_version(void);

/* 可自定义源：内部保存一份拷贝，传 NULL 恢复内置列表。
 * 格式：一行 "站名<TAB>URL" */
int  bear_live_set_feeds(const char *lines);

#ifdef __cplusplus
}
#endif

#endif