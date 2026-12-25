#include "common.h"

/* ================= bearweb doctor：索引体检 =================
 * 自己爬、自己索引的库，问题不会自己暴露：正文截断了一半、日期没解析出来、
 * 同一篇文章因为 URL 带参数被重复收录……这些都还能搜到，只是质量悄悄变差。
 * 这个命令把每个文档扫一遍，输出一份可行动的体检报告。 */

typedef struct {
    uint64_t n;
    uint64_t body_empty;      /* 正文 NULL 或 0 字节 */
    uint64_t body_short;      /* 正文 < 200 字节，几乎不可读 */
    uint64_t no_title;
    uint64_t no_date;
    uint64_t old_date;        /* 早于 1990：多半是解析错了 */
    uint64_t future_date;     /* 晚于明天：活动页/预告页常见的"举办日期" */
    uint64_t no_url;
    uint64_t dup_url;
    uint64_t body_bytes;
    uint32_t body_min, body_max;
    uint64_t short_examples, empty_examples;
} DocAudit;

/* URL 去重表：开放寻址，容量取 2 的幂且远大于页数 */
typedef struct {
    uint64_t *keys;
    size_t cap, n;
} HashSet;

static void hs_init(HashSet *h, size_t want) {
    h->cap = 16;
    while (h->cap < want * 2) h->cap <<= 1;
    h->keys = (uint64_t *)xmalloc(h->cap * sizeof(uint64_t));
    memset(h->keys, 0, h->cap * sizeof(uint64_t));
    h->n = 0;
}

/* 0 当空槽：把哈希值 or 1，避免真值 0 与空混淆（冲突代价可忽略） */
static int hs_add(HashSet *h, uint64_t k) {
    k |= 1;
    size_t i = (size_t)(k & (h->cap - 1));
    for (;;) {
        if (h->keys[i] == 0) { h->keys[i] = k; h->n++; return 1; }
        if (h->keys[i] == k) return 0;
        i = (i + 1) & (h->cap - 1);
    }
}

static uint32_t today_num(void) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    return (uint32_t)((tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday);
}

int cmd_doctor(const char *dbdir) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }

    DocAudit a;
    memset(&a, 0, sizeof(a));
    a.body_min = UINT32_MAX;
    HashSet hs;
    hs_init(&hs, (size_t)db.ndocs + 16);

    /* 站点分布 */
    enum { SMAX = 4096 };
    static SiteCount sites[SMAX];
    int nsites = 0;

    uint32_t today = today_num();

    for (int s = 0; s < db.nseg; s++) {
        const Seg *sg = &db.segs[s];
        for (uint32_t i = 0; i < sg->ndocs; i++) {
            DocInfo di;
            doc_get(sg, i, &di);
            a.n++;
            if (!di.url || !di.urllen) a.no_url++;
            else {
                uint64_t h = hash64(di.url, di.urllen);
                if (!hs_add(&hs, h)) a.dup_url++;
                /* 站点计数 */
                char hbuf[128];
                if (url_host_of_len(di.url, di.urllen, hbuf, sizeof(hbuf)) == 0 && hbuf[0]) {
                    size_t hl = strlen(hbuf);
                    int got = -1;
                    for (int k = 0; k < nsites; k++)
                        if (sites[k].host[hl] == 0 && !memcmp(sites[k].host, hbuf, hl)) { got = k; break; }
                    if (got >= 0) sites[got].n++;
                    else if (nsites < SMAX) {
                        snprintf(sites[nsites].host, sizeof(sites[nsites].host), "%s", hbuf);
                        sites[nsites].n = 1;
                        nsites++;
                    }
                }
            }
            if (!di.title || !di.titlelen) a.no_title++;
            if (!di.date) a.no_date++;
            else if (di.date < 19900101u) a.old_date++;
            else if (di.date > today + 1) a.future_date++;

            if (!di.body || !di.bodylen) {
                a.body_empty++;
                if (a.empty_examples < 5) {
                    char ub[1024] = "(无 URL)";
                    if (di.url) {
                        size_t ul = di.urllen < 1023 ? di.urllen : 1023;
                        memcpy(ub, di.url, ul);
                        ub[ul] = 0;
                    }
                    printf("  ! 空正文  %s\n", ub);
                    a.empty_examples++;
                }
                continue;
            }
            a.body_bytes += di.bodylen;
            if (di.bodylen < a.body_min) a.body_min = di.bodylen;
            if (di.bodylen > a.body_max) a.body_max = di.bodylen;
            if (di.bodylen < 200) {
                a.body_short++;
                if (a.short_examples < 5) {
                    char ub[1024] = "(无 URL)";
                    if (di.url) {
                        size_t ul = di.urllen < 1023 ? di.urllen : 1023;
                        memcpy(ub, di.url, ul);
                        ub[ul] = 0;
                    }
                    printf("  ! 正文过短 (%u B)  %s\n", di.bodylen, ub);
                    a.short_examples++;
                }
            }
        }
    }

    /* 段大小分布 */
    int tiny = 0, small = 0, big = 0;
    uint32_t seg_min = UINT32_MAX, seg_max = 0;
    for (int s = 0; s < db.nseg; s++) {
        uint32_t n = db.segs[s].ndocs;
        if (n < seg_min) seg_min = n;
        if (n > seg_max) seg_max = n;
        if (n < 20) tiny++;
        else if (n < 200) small++;
        else big++;
    }
    if (!db.nseg) seg_min = 0;

    /* ---------- 报告 ---------- */
    printf("\n索引体检  %s  (BearWeb %s)\n", dbdir, BW_VERSION);
    printf("────────────────────────────────────────────\n");
    printf("规模\n");
    printf("  网页        %llu\n", (unsigned long long)a.n);
    printf("  段          %d   （<20 页的碎段 %d，20–200 页 %d，>=200 页 %d）\n",
           db.nseg, tiny, small, big);
    printf("  段内页数    最少 %u / 最多 %u\n", seg_min, seg_max);
    printf("  唯一 URL    %llu\n", (unsigned long long)hs.n);

    printf("\n正文\n");
    double avg = a.n ? (double)a.body_bytes / (double)a.n : 0;
    printf("  总字节      %.1f MB\n", a.body_bytes / 1048576.0);
    printf("  平均长度    %.0f 字节\n", avg);
    printf("  最短/最长   %u / %u 字节\n", a.body_empty ? 0 : a.body_min, a.body_max);
    printf("  空正文      %llu  (%.2f%%)\n", (unsigned long long)a.body_empty,
           a.n ? 100.0 * (double)a.body_empty / (double)a.n : 0);
    printf("  过短(<200B) %llu  (%.2f%%)\n", (unsigned long long)a.body_short,
           a.n ? 100.0 * (double)a.body_short / (double)a.n : 0);

    printf("\n元数据\n");
    printf("  缺标题      %llu  (%.2f%%)\n", (unsigned long long)a.no_title,
           a.n ? 100.0 * (double)a.no_title / (double)a.n : 0);
    printf("  缺日期      %llu  (%.2f%%)\n", (unsigned long long)a.no_date,
           a.n ? 100.0 * (double)a.no_date / (double)a.n : 0);
    printf("  日期过早    %llu  (早于 1990，多半解析错)\n", (unsigned long long)a.old_date);
    printf("  日期在未来  %llu  (活动页/预告页里的是举办日期)\n", (unsigned long long)a.future_date);
    printf("  重复 URL    %llu  (%.2f%%)\n", (unsigned long long)a.dup_url,
           a.n ? 100.0 * (double)a.dup_url / (double)a.n : 0);
    printf("  缺 URL      %llu\n", (unsigned long long)a.no_url);

    /* 站点 top 10 */
    for (int i = 0; i < nsites; i++) {
        int best = i;
        for (int k = i + 1; k < nsites; k++) if (sites[k].n > sites[best].n) best = k;
        if (best != i) { SiteCount t = sites[i]; sites[i] = sites[best]; sites[best] = t; }
    }
    printf("\n站点分布  %d 个（前 10）\n", nsites);
    for (int i = 0; i < nsites && i < 10; i++)
        printf("  %-38s %6d  (%.1f%%)\n", sites[i].host, sites[i].n,
               100.0 * sites[i].n / (double)(a.n ? a.n : 1));

    /* ---------- 结论 ---------- */
    printf("\n结论\n");
    int issues = 0;
    if (a.body_empty + a.body_short > a.n / 100) {
        printf("  · 正文质量：空/过短占比超过 1%%，建议检查抓取端（可能是反爬返回了空壳页）\n");
        issues++;
    }
    if (a.dup_url > a.n / 100) {
        printf("  · 重复收录：超过 1%%，抓取前应做 URL 规范化（去 utm_*、去尾斜杠、统一小写域名）\n");
        issues++;
    }
    if (a.no_date * 10 > a.n) {
        printf("  · 日期缺失：超过 10%%，时间筛选和「最新收录」会漏掉这些页\n");
        issues++;
    }
    if (tiny * 10 > db.nseg && db.nseg > 20) {
        printf("  · 段碎片：碎段占比过高，启动时要 open 的文件数会线性增长（加索引合并前先看「索引装载」耗时）\n");
        issues++;
    }
    if (!issues) printf("  · 未发现明显问题\n");
    printf("\n");

    free(hs.keys);
    db_close(&db);
    return 0;
}