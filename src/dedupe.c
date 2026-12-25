#include "common.h"

/* ================= bearweb dedupe：去重 + 重整 =================
 * 早期版本只在"同一会话内"去重，跨会话反复抓同一篇文章，库里会攒下重复页
 * （实测 56,856 页里有 7,322 页是重复的，占 12.9%）。重复页不只是浪费磁盘：
 * 它们会以"同一篇文章出现 6 次"的形式直接污染搜索结果。
 *
 * 做法是保守的：把全库读出来按 URL 归并，同一个 URL 只保留正文最长的一份，
 * 重新分词写成一个新库，成功后再把目录换过去。旧库改名留存，确认没问题再删。 */

typedef struct {
    char *url;
    size_t ulen;
    uint64_t h;
    uint32_t bodylen;
    int seg;
    uint32_t loc;
    int used;
} UEnt;

typedef struct {
    UEnt *ents;
    size_t n, cap;
    size_t *idx;      /* ents 下标 + 1，0 表示空 */
    size_t icap;
} UMap;

static void umap_init(UMap *m, size_t want) {
    size_t cap = 1u << 12;
    while (cap < want * 2) cap <<= 1;
    m->icap = cap;
    m->idx = (size_t *)xmalloc(cap * sizeof(size_t));
    memset(m->idx, 0, cap * sizeof(size_t));
    m->n = 0;
    m->cap = 0;
    m->ents = NULL;
}

static void umap_free(UMap *m) {
    for (size_t i = 0; i < m->n; i++) free(m->ents[i].url);
    free(m->ents);
    free(m->idx);
}

/* 返回该 URL 在 ents 里的下标；不存在则插入 */
static size_t umap_slot(UMap *m, const char *url, size_t ulen, uint64_t h, int *isnew) {
    if ((m->n + 1) * 10 >= m->icap * 7) {
        size_t ncap = m->icap * 2;
        size_t *ni = (size_t *)xmalloc(ncap * sizeof(size_t));
        memset(ni, 0, ncap * sizeof(size_t));
        for (size_t i = 0; i < m->n; i++) {
            size_t j = (size_t)(m->ents[i].h & (ncap - 1));
            while (ni[j]) j = (j + 1) & (ncap - 1);
            ni[j] = i + 1;
        }
        free(m->idx);
        m->idx = ni;
        m->icap = ncap;
    }
    size_t i = (size_t)(h & (m->icap - 1));
    while (m->idx[i]) {
        size_t k = m->idx[i] - 1;
        if (m->ents[k].h == h && m->ents[k].ulen == ulen &&
            !memcmp(m->ents[k].url, url, ulen)) {
            *isnew = 0;
            return k;
        }
        i = (i + 1) & (m->icap - 1);
    }
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 4096;
        m->ents = (UEnt *)xrealloc(m->ents, m->cap * sizeof(UEnt));
    }
    UEnt *e = &m->ents[m->n];
    e->url = (char *)xmalloc(ulen + 1);
    memcpy(e->url, url, ulen);
    e->url[ulen] = 0;
    e->ulen = ulen;
    e->h = h;
    e->bodylen = 0;
    e->seg = -1;
    e->loc = 0;
    e->used = 0;
    m->idx[i] = m->n + 1;
    *isnew = 1;
    return m->n++;
}

/* 导航页判定：标签页、分类页、专题页这些页面没有独立内容，
   收录它们既占抓取预算，又会在搜索结果里用"栏目名"冒充文章标题。
   只挑明显是列表的路径形态，专栏页（如 tmtpost 的 /column/123）是文章，不在此列。 */
static int url_is_listing(const char *u, size_t n) {
    static const char *PAT[] = { "/tag/", "/tags/", "/category/", "/channel/",
                                 "/label/", "/specials/", "/topics/", "/topic/" };
    for (size_t k = 0; k < sizeof(PAT) / sizeof(PAT[0]); k++) {
        size_t pl = strlen(PAT[k]);
        for (size_t i = 0; i + pl <= n; i++)
            if (!memcmp(u + i, PAT[k], pl)) return 1;
    }
    /* ?page_id=101 这种 WordPress 列表 */
    static const char *PID = "page_id=";
    size_t pl = strlen(PID);
    for (size_t i = 0; i + pl <= n; i++)
        if (!memcmp(u + i, PID, pl)) return 1;
    return 0;
}

/* 从 URL 里猜日期：/2026/12/13/、/2026-12-13-、/20261213、/2026/12/13_ */
static uint32_t url_date_guess(const char *u, size_t n) {
    char ub[1024];
    size_t ul = n < sizeof(ub) - 1 ? n : sizeof(ub) - 1;
    memcpy(ub, u, ul);
    ub[ul] = 0;
    u = ub;
    n = ul;
    for (size_t i = 0; i + 8 <= n && i < 400; i++) {
        if (u[i] != '2' || u[i+1] != '0') continue;
        int y = 0, m = 0, d = 0;
        if (sscanf(u + i, "%4d", &y) != 1) continue;
        if (y < 1995 || y > 2100) continue;
        const char *p = u + i + 4;
        if (*p == '/' || *p == '-' || *p == '_') {
            if (sscanf(p + 1, "%2d", &m) != 1) continue;
            const char *q = p + 3;
            if (*q != '/' && *q != '-' && *q != '_') continue;
            if (sscanf(q + 1, "%2d", &d) != 1) continue;
        } else if (isdigit((unsigned char)*p)) {
            if (sscanf(p, "%2d%2d", &m, &d) != 2) continue;
        } else continue;
        if (m >= 1 && m <= 12 && d >= 1 && d <= 31)
            return (uint32_t)(y * 10000 + m * 100 + d);
    }
    return 0;
}

/* dump 格式的一行：url \t date \t title \t body（正文里的 \n \t \\ 转义） */
/* 归并用的 key：URL 先规范化（去跟踪参数、统一 host 大小写、清理 ./.. 与结尾斜杠）。
   这样 ifanr.com/1701115 和 ifanr.com/1701115?utm_source=rss 会被认成同一篇。 */
static const char *norm_key(const DocInfo *di, char *buf, size_t cap) {
    size_t tl = di->urllen < cap - 1 ? di->urllen : cap - 1;
    memcpy(buf, di->url, tl);
    buf[tl] = 0;
    char *nu = url_normalize(buf);
    if (nu) { snprintf(buf, cap, "%s", nu); free(nu); }
    return buf;
}

static void put_line(FILE *f, const DocInfo *di, uint32_t date_override) {
    fwrite(di->url, 1, di->urllen, f);
    fprintf(f, "\t%u\t", date_override);
    if (di->title && di->titlelen) fwrite(di->title, 1, di->titlelen, f);
    fputc('\t', f);
    for (uint32_t i = 0; i < di->bodylen; i++) {
        unsigned char c = (unsigned char)di->body[i];
        if (c == '\n') fputs("\\n", f);
        else if (c == '\t') fputs("\\t", f);
        else if (c == '\r') continue;
        else if (c == '\\') fputs("\\\\", f);
        else fputc(c, f);
    }
    fputc('\n', f);
}

int cmd_dedupe(const char *dbdir, int per_seg, int apply, int drop_listing, int fix_date) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }

    UMap m;
    umap_init(&m, (size_t)db.ndocs + 16);
    uint64_t total = 0, replaced = 0, dropped = 0, dated = 0;

    /* 第一遍：同一 URL 只留正文最长的那份（正文更长通常意味着抓得更完整） */
    for (int s = 0; s < db.nseg; s++) {
        const Seg *sg = &db.segs[s];
        for (uint32_t i = 0; i < sg->ndocs; i++) {
            DocInfo di;
            doc_get(sg, i, &di);
            if (!di.url || !di.urllen) continue;
            if (drop_listing && url_is_listing(di.url, di.urllen)) { dropped++; continue; }
            total++;
            int isnew = 0;
            char kb[2048];
            const char *kk = norm_key(&di, kb, sizeof(kb));
            size_t kl = strlen(kk);
            size_t k = umap_slot(&m, kk, kl, hash64(kk, kl), &isnew);
            UEnt *e = &m.ents[k];
            if (isnew) {
                e->bodylen = di.bodylen;
                e->seg = s;
                e->loc = i;
            } else if (di.bodylen > e->bodylen) {
                e->bodylen = di.bodylen;
                e->seg = s;
                e->loc = i;
                replaced++;
            }
        }
    }

    uint64_t dup = total - m.n;
    printf("去重：%llu 页 → %llu 条唯一 URL（重复 %llu，其中 %llu 次被更完整的版本替换）\n",
           (unsigned long long)total, (unsigned long long)m.n,
           (unsigned long long)dup, (unsigned long long)replaced);
    if (drop_listing)
        printf("剔除导航页：%llu 条（标签/分类/专题页）\n", (unsigned long long)dropped);

    if (!dup && !apply && !dropped) {
        printf("没有重复，什么都不用做。\n");
        umap_free(&m);
        db_close(&db);
        return 0;
    }
    if (!apply) {
        printf("这是预览（--apply 才真正重建）。重建会把 %llu 页重新分词写成新库，约 1–3 分钟。\n",
               (unsigned long long)m.n);
        umap_free(&m);
        db_close(&db);
        return 0;
    }

    char tsv[1400], newdir[1400], bakdir[1400];
    snprintf(tsv, sizeof(tsv), "%s.dedupe.tsv", dbdir);
    snprintf(newdir, sizeof(newdir), "%s.new", dbdir);
    snprintf(bakdir, sizeof(bakdir), "%s.bak", dbdir);

    /* 第二遍：按归并结果写出语料 */
    FILE *f = fopen(tsv, "wb");
    if (!f) { fprintf(stderr, "bearweb: 写不了 %s\n", tsv); umap_free(&m); db_close(&db); return 1; }
    uint64_t written = 0;
    for (int s = 0; s < db.nseg; s++) {
        const Seg *sg = &db.segs[s];
        for (uint32_t i = 0; i < sg->ndocs; i++) {
            DocInfo di;
            doc_get(sg, i, &di);
            if (!di.url || !di.urllen) continue;
            if (drop_listing && url_is_listing(di.url, di.urllen)) continue;
            int isnew = 0;
            char kb2[2048];
            const char *kk2 = norm_key(&di, kb2, sizeof(kb2));
            size_t kl2 = strlen(kk2);
            size_t k = umap_slot(&m, kk2, kl2, hash64(kk2, kl2), &isnew);
            if (isnew) continue;
            UEnt *e = &m.ents[k];
            if (e->used || e->seg != s || e->loc != i) continue;
            e->used = 1;
            uint32_t d = di.date;
            if (!d && fix_date) {
                d = url_date_guess(di.url, di.urllen);
                if (d) dated++;
            }
            put_line(f, &di, d);
            written++;
        }
    }
    fclose(f);
    db_close(&db);
    printf("语料写出 %llu 行 → %s\n", (unsigned long long)written, tsv);
    if (fix_date) printf("从 URL 补出日期：%llu 条\n", (unsigned long long)dated);

    /* 建新库 */
    char cmd[3000];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", newdir);
    if (system(cmd) != 0) { fprintf(stderr, "bearweb: 清不掉 %s\n", newdir); umap_free(&m); return 1; }
    if (cmd_import2(newdir, tsv, per_seg) != 0) {
        fprintf(stderr, "bearweb: 重建失败，原库未动\n");
        umap_free(&m);
        return 1;
    }

    /* 换目录：旧库先改名留底，新库顶上去。分步执行，避免长路径拼进一条命令。 */
    if (strlen(bakdir) + 20 >= sizeof(cmd) || strlen(dbdir) + 20 >= sizeof(cmd) ||
        strlen(newdir) + 20 >= sizeof(cmd)) {
        fprintf(stderr, "bearweb: 目录路径过长，拒绝执行替换命令\n");
        umap_free(&m);
        return 1;
    }
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", bakdir);
    if (system(cmd) != 0) { fprintf(stderr, "bearweb: 清不掉备份目录 %s\n", bakdir); umap_free(&m); return 1; }
    snprintf(cmd, sizeof(cmd), "mv '%s' '%s'", dbdir, bakdir);
    if (system(cmd) != 0) { fprintf(stderr, "bearweb: 原库改名失败，原库仍在 %s\n", dbdir); umap_free(&m); return 1; }
    snprintf(cmd, sizeof(cmd), "mv '%s' '%s'", newdir, dbdir);
    if (system(cmd) != 0) {
        fprintf(stderr, "bearweb: 目录替换失败，原库已在 %s，新库在 %s\n", bakdir, newdir);
        umap_free(&m);
        return 1;
    }
    printf("完成。旧库留在 %s（确认无误后 rm -rf 即可）\n", bakdir);
    /* 中间语料动辄两三百 MB（43k 页 × 全文 TSV），库已经换好了就没必要留在磁盘上。
       以前只打印「可以删」，结果 vacuum / dedupe 跑一次就攒一个 .dedupe.tsv。 */
    if (remove(tsv) == 0) printf("已清理中间语料 %s\n", tsv);
    else printf("语料中间文件 %s 可以手动删。\n", tsv);
    umap_free(&m);
    return 0;
}