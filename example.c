/*
 * BearWeb Live SDK — C 调用示例
 * Copyright (c) 2026 BearSearch
 * SPDX-License-Identifier: MIT
 * 完整许可见随包 LICENSE；可自由使用、修改、合并、再分发。
 */
#include <stdlib.h>
#include <string.h>
/* 最小示例：链接 libbearlive.so，调一次实时检索
 *
 *   gcc -O2 example.c -L. -lbearlive -o example -Wl,-rpath,'$ORIGIN'
 *   ./example 苹果
 */
#include <stdio.h>
#include "src/bearlive.h"

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "用法: %s 关键词 [--fetch N]\n", argv[0]); return 1; }
    int fetch = 0;
    if (argc >= 4 && !strcmp(argv[2], "--fetch")) fetch = atoi(argv[3]);

    BLResult r;
    if (bear_live_search(argv[1], 10, fetch, &r) != 0) {
        fprintf(stderr, "检索失败\n");
        return 1;
    }
    printf("libbearlive %s｜「%s」%d 条，%d 源 / %d 条内容，%ld ms\n\n",
           bear_live_version(), argv[1], r.matched, r.feeds, r.docs, r.ms);
    for (int i = 0; i < r.n; i++) {
        printf("%2d. %s\n    %s  %s\n    %s\n", i + 1,
               r.items[i].title, r.items[i].site, r.items[i].date, r.items[i].url);
        if (r.items[i].snippet[0]) printf("    %s\n", r.items[i].snippet);
        printf("\n");
    }
    bear_live_free(&r);
    return 0;
}