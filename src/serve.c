#include "common.h"
#include "ui_html.h"
#include "bearlive.h"
#include "pwa.h"


/* ---------- /api/search 结果缓存 ----------
 * 这个环境的瓶颈是网络盘 mmap 缺页，同一条查询重复执行要重走一遍随机读。
 * 缓存 24 条、3 分钟过期：翻页返回、刷新、切换回来都直接命中。 */
#define QCACHE 24
#define QC_TTL 180
typedef struct { char key[1200]; Buf out; long ts; } QEnt;
static QEnt g_qc[QCACHE];
static pthread_mutex_t g_qc_mu = PTHREAD_MUTEX_INITIALIZER;

static int dym_from_titles(Db *db, const char *q, char out[][72], int maxn);

static int qc_get(const char *key, Buf *dst) {
    long now = (long)time(NULL);
    int hit = 0;
    pthread_mutex_lock(&g_qc_mu);
    for (int i = 0; i < QCACHE; i++) {
        if (g_qc[i].out.p && g_qc[i].ts && now - g_qc[i].ts <= QC_TTL && !strcmp(g_qc[i].key, key)) {
            buf_add(dst, g_qc[i].out.p, g_qc[i].out.len);
            hit = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_qc_mu);
    return hit;
}
static void qc_put(const char *key, const Buf *src) {
    long now = (long)time(NULL);
    pthread_mutex_lock(&g_qc_mu);
    int slot = 0;
    for (int i = 1; i < QCACHE; i++)
        if (g_qc[i].ts < g_qc[slot].ts) slot = i;
    buf_free(&g_qc[slot].out);
    buf_init(&g_qc[slot].out);
    buf_add(&g_qc[slot].out, src->p, src->len);
    snprintf(g_qc[slot].key, sizeof(g_qc[slot].key), "%s", key);
    g_qc[slot].ts = now;
    pthread_mutex_unlock(&g_qc_mu);
}

/* ---------- 点击反馈 ----------
 * 排序只看正文相似度的老问题：「苹果」前几条常是没人想看的旧页面。
 * 用户点哪条，就是最直接的"这条有用"信号——记下来，下次同一查询把它往前挪。
 * 表用开放寻址，启动时把 clicks.log 全读进内存，之后一次查询只查几次哈希。 */
#define CK_SLOTS (1u << 16)
typedef struct { uint64_t h; int n; char *q; char *url; } CEnt;
static CEnt *g_ck;
static pthread_mutex_t g_ck_mu = PTHREAD_MUTEX_INITIALIZER;

static void qc_flush(void) {
    pthread_mutex_lock(&g_qc_mu);
    for (int i = 0; i < QCACHE; i++) g_qc[i].ts = 0;
    pthread_mutex_unlock(&g_qc_mu);
}

static uint64_t ck_hash(const char *q, const char *url) {
    Buf b;
    buf_init(&b);
    buf_str(&b, q);
    buf_byte(&b, 1);
    buf_str(&b, url);
    uint64_t h = hash64(b.p, b.len);
    buf_free(&b);
    return h;
}

static CEnt *ck_probe(const char *q, const char *url, uint64_t h, int create) {
    if (!g_ck) {
        if (!create) return NULL;
        g_ck = (CEnt *)xmalloc(sizeof(CEnt) * CK_SLOTS);
        memset(g_ck, 0, sizeof(CEnt) * CK_SLOTS);
    }
    size_t i = (size_t)(h & (CK_SLOTS - 1));
    for (size_t k = 0; k < CK_SLOTS; k++) {
        CEnt *e = &g_ck[i];
        if (!e->q) {
            if (!create) return NULL;
            e->h = h;
            e->n = 0;
            e->q = xstrdup(q);
            e->url = xstrdup(url);
            return e;
        }
        if (e->h == h && !strcmp(e->q, q) && !strcmp(e->url, url)) return e;
        i = (i + 1) & (CK_SLOTS - 1);
    }
    return NULL;
}

/* 日志格式：<时间>\t<查询>\t<网址>。只用来累加，不做时间衰减——
   自建库查询量本来就小，衰减会让刚学到的偏好立刻失效。
   写入前把制表符/换行/回车等控制字符换成空格：否则查询或网址里带
   一个 \n 就会拆成两行，污染后续按 \t 解析的日志格式。 */
static void log_field(const char *in, char *out, size_t outsz) {
    if (!in || outsz == 0) { if (outsz) out[0] = 0; return; }
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < outsz; p++) {
        char c = *p;
        if (c == '\t' || c == '\n' || c == '\r' || (unsigned char)c < 0x20) c = ' ';
        out[o++] = c;
    }
    out[o] = 0;
}

static void ck_log(const char *dbroot, const char *q, const char *url) {
    char p[1200];
    snprintf(p, sizeof(p), "%s/clicks.log", dbroot);
    FILE *f = fopen(p, "a");
    if (!f) return;
    char qc[256], uc[1024];
    log_field(q, qc, sizeof(qc));
    log_field(url, uc, sizeof(uc));
    fprintf(f, "%ld\t%s\t%s\n", (long)time(NULL), qc, uc);
    fclose(f);
}

void click_load(const char *dbroot) {
    char p[1200];
    snprintf(p, sizeof(p), "%s/clicks.log", dbroot);
    FILE *f = fopen(p, "r");
    if (!f) return;
    char line[2600];
    long n = 0;
    pthread_mutex_lock(&g_ck_mu);
    while (fgets(line, sizeof(line), f)) {
        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        char *t2 = strchr(t1 + 1, '\t');
        if (!t2) continue;
        *t1 = 0; *t2 = 0;
        char *nl = strchr(t2 + 1, '\n');
        if (nl) *nl = 0;
        const char *q = t1 + 1, *url = t2 + 1;
        if (!q[0] || !url[0]) continue;
        CEnt *e = ck_probe(q, url, ck_hash(q, url), 1);
        if (e) { e->n++; n++; }
    }
    pthread_mutex_unlock(&g_ck_mu);
    fclose(f);
    if (n) fprintf(stderr, "点击反馈已载入：%ld 次\n", n);
}

void click_add(const char *dbroot, const char *q, const char *url) {
    size_t ql = strlen(q), ul = strlen(url);
    if (ql < 2 || ql > 200 || ul < 8 || ul > 1000) return;
    if (strstr(q, "site:") || strchr(q, '"')) return;   /* 高级语法不进学习 */
    pthread_mutex_lock(&g_ck_mu);
    CEnt *e = ck_probe(q, url, ck_hash(q, url), 1);
    if (e) e->n++;
    pthread_mutex_unlock(&g_ck_mu);
    ck_log(dbroot, q, url);
    qc_flush();     /* 排序变了，旧缓存必须作废 */
}

/* 返回要加在 score 上的量：点过 1 次 +1.4，2 次 +2.2，10 次 +4.8 */
static double ck_boost(const char *q, const char *url) {
    if (!g_ck) return 0;
    uint64_t h = ck_hash(q, url);
    double b = 0;
    pthread_mutex_lock(&g_ck_mu);
    CEnt *e = ck_probe(q, url, h, 0);
    if (e && e->n > 0) b = 1.4 * (double)e->n / (double)(e->n + 1) + 0.5 * (e->n > 1 ? 1 : 0);
    pthread_mutex_unlock(&g_ck_mu);
    return b;
}

/* 前向声明（lv_emit 在 send_resp 定义之前就要用） */
static void send_all(int fd, const void *buf, size_t n);
static void send_resp(int fd, int code, const char *ctype, const void *body, size_t n);
static __thread int t_client_gz = 0;

/* ---------- /api/live：实时检索（不碰索引库，走独立线程） ---------- */
#define LVCACHE 6
#define LV_TTL  180          /* 秒：同一问句 3 分钟内复用，翻页不重复抓 */
typedef struct {
    char q[1024];
    long ts;
    int  n;
    BLRItem *items;
    int  matched, feeds, feeds_ok, docs;
    long ms, feed_ms;
} LvCache;
static LvCache g_lv[LVCACHE];
static pthread_mutex_t g_lv_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_lv_active = 0;

typedef struct { int fd; char q[1024]; int n; } LvJob;

static void lv_emit(int fd, const char *q, BLRItem *items, int n,
                    int matched, int feeds, int feeds_ok, int docs, long ms, long feed_ms, int cached) {
    Buf out;
    buf_init(&out);
    buf_str(&out, "{\"ok\":true,\"cached\":");
    buf_str(&out, cached ? "true" : "false");
    buf_str(&out, ",\"q\":");
    buf_json(&out, q);
    buf_str(&out, ",\"matched\":");
    buf_printf(&out, "%ld", (long)matched);
    buf_str(&out, ",\"feeds\":");
    buf_printf(&out, "%ld", (long)feeds);
    buf_str(&out, ",\"feeds_ok\":");
    buf_printf(&out, "%ld", (long)feeds_ok);
    buf_str(&out, ",\"docs\":");
    buf_printf(&out, "%ld", (long)docs);
    buf_str(&out, ",\"ms\":");
    buf_printf(&out, "%ld", (long)ms);
    buf_str(&out, ",\"feed_ms\":");
    buf_printf(&out, "%ld", (long)feed_ms);
    buf_str(&out, ",\"hits\":[");
    for (int i = 0; i < n; i++) {
        if (i) buf_str(&out, ",");
        buf_str(&out, "{\"title\":");
        buf_json(&out, items[i].title);
        buf_str(&out, ",\"url\":");
        buf_json(&out, items[i].url);
        buf_str(&out, ",\"site\":");
        buf_json(&out, items[i].site);
        buf_str(&out, ",\"date\":");
        buf_json(&out, items[i].date);
        buf_str(&out, ",\"snippet\":");
        buf_json(&out, items[i].snippet);
        buf_str(&out, "}");
    }
    buf_str(&out, "]}");
    send_resp(fd, 200, "application/json; charset=utf-8", out.p, out.len);
    buf_free(&out);
}

static void *lv_worker(void *arg) {
    LvJob *j = (LvJob *)arg;
    BLResult r;
    memset(&r, 0, sizeof(r));
    if (bear_live_search(j->q, j->n, 0, &r) == 0) {
        /* 放进缓存（覆盖最旧的一格） */
        pthread_mutex_lock(&g_lv_mu);
        int slot = 0;
        for (int i = 1; i < LVCACHE; i++)
            if (g_lv[i].ts < g_lv[slot].ts) slot = i;
        free(g_lv[slot].items);
        g_lv[slot].items = r.items;
        g_lv[slot].n = r.n;
        g_lv[slot].matched = r.matched;
        g_lv[slot].feeds = r.feeds;
        g_lv[slot].feeds_ok = r.feeds_ok;
        g_lv[slot].docs = r.docs;
        g_lv[slot].ms = r.ms;
        g_lv[slot].feed_ms = r.feed_ms;
        g_lv[slot].ts = (long)time(NULL);
        snprintf(g_lv[slot].q, sizeof(g_lv[slot].q), "%s", j->q);
        lv_emit(j->fd, j->q, r.items, r.n, r.matched, r.feeds, r.feeds_ok, r.docs, r.ms, r.feed_ms, 0);
        /* 发射期间持锁，避免另一个实时请求淘汰同一槽位并释放 items */
        pthread_mutex_unlock(&g_lv_mu);
        /* items 已交给缓存，不清空 */
    } else {
        send_resp(j->fd, 500, "application/json; charset=utf-8", "{\"ok\":false}", 11);
    }
    close(j->fd);
    free(j);
    __sync_sub_and_fetch(&g_lv_active, 1);
    return NULL;
}

/* 命中缓存就直接回，否则起线程去抓（主循环不等它） */
static void lv_handle(int fd, const char *q, int n) {
    long now = (long)time(NULL);
    pthread_mutex_lock(&g_lv_mu);
    for (int i = 0; i < LVCACHE; i++) {
        if (g_lv[i].items && g_lv[i].ts && now - g_lv[i].ts <= LV_TTL && !strcmp(g_lv[i].q, q)) {
            LvCache c = g_lv[i];          /* 复制元信息，items 只读 */
            lv_emit(fd, q, c.items, c.n, c.matched, c.feeds, c.feeds_ok, c.docs, c.ms, c.feed_ms, 1);
            /* 发射期间持锁，避免槽位被并发淘汰 */
            pthread_mutex_unlock(&g_lv_mu);
            close(fd);
            return;
        }
    }
    pthread_mutex_unlock(&g_lv_mu);

    if (g_lv_active >= 3) {               /* 同时最多 3 个，防止把线程打爆 */
        send_resp(fd, 503, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"busy\"}", 26);
        close(fd);
        return;
    }
    LvJob *j = calloc(1, sizeof(LvJob));
    if (!j) { close(fd); return; }
    j->fd = fd;
    j->n = n;
    snprintf(j->q, sizeof(j->q), "%s", q);
    pthread_t th;
    __sync_add_and_fetch(&g_lv_active, 1);
    if (pthread_create(&th, NULL, lv_worker, j) != 0) {
        __sync_sub_and_fetch(&g_lv_active, 1);
        free(j);
        send_resp(fd, 500, "application/json; charset=utf-8", "{\"ok\":false}", 11);
        close(fd);
        return;
    }
    pthread_detach(th);
}

static void *db_warmup_thead(void *arg) { db_warmup((Db *)arg); return NULL; }

static void send_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, p + off, n - off, 0);
        if (w <= 0) return;
        off += (size_t)w;
    }
}
static void send_resp(int fd, int code, const char *ctype, const void *body, size_t n) {
    char head[640];
    const char *reason = code == 200 ? "OK" : (code == 404 ? "Not Found" : "Bad Request");
    /* 小响应不值得压：光是 gzip 头尾就 18 字节，压缩收益还不如握手开销 */
    void *gz = NULL;
    size_t gzn = 0;
    if (t_client_gz && n >= 1024 && gz_deflate(body, n, &gz, &gzn) == 0 && gzn < n) {
        int hl = snprintf(head, sizeof(head),
                          "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                          "Content-Encoding: gzip\r\nVary: Accept-Encoding\r\n"
                          "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                          code, reason, ctype, gzn);
        send_all(fd, head, (size_t)hl);
        send_all(fd, gz, gzn);
        free(gz);
        return;
    }
    int hl = snprintf(head, sizeof(head),
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                      "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                      code, reason, ctype, n);
    send_all(fd, head, (size_t)hl);
    if (n) send_all(fd, body, n);
}
static void get_param(const char *query, const char *key, char *out, size_t outsz) {
    out[0] = 0;
    size_t kl = strlen(key);
    const char *p = query;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char *v = p + kl + 1;
            const char *e = strchr(v, '&');
            if (!e) e = v + strlen(v);
            /* 边解码边截断：原来先按原始百分号编码长度截进 out，中文一个词占 9 字节，
               长查询被截在半个 %E5 或半个 UTF-8 字符上，返回的 JSON 直接非法 UTF-8。
               解码到上限后，再把末尾不完整的多字节序列整个丢掉。 */
            size_t o = 0;
            for (const char *q = v; q < e && o + 1 < outsz; q++) {
                if (*q == '+') out[o++] = ' ';
                else if (*q == '%' && q + 2 < e && isxdigit((unsigned char)q[1]) && isxdigit((unsigned char)q[2])) {
                    char h[3] = { q[1], q[2], 0 };
                    out[o++] = (char)strtol(h, NULL, 16);
                    q += 2;
                } else out[o++] = *q;
            }
            if (o > 0) {
                size_t back = 0;
                while (back < 3 && back < o) {
                    unsigned char c = (unsigned char)out[o - 1 - back];
                    if ((c & 0xC0) == 0x80) { back++; continue; }
                    size_t need = c < 0x80 ? 1 : (c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1);
                    if (back + 1 < need) o -= back + 1;   /* 丢掉不完整的尾巴 */
                    break;
                }
            }
            out[o] = 0;
            return;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
}

static void site_of(const char *url, uint32_t len, char *out, size_t outsz) {
    out[0] = 0;
    url_host_of_len(url, len, out, outsz);
}


/* ---------- 结果页的站点多样性 ----------
 * BM25 排出来的前 10 条可能全来自同一个站（同一站的写作风格、栏目结构相似，
 * 分数天然扎堆）。对"读结果的人"来说，这是冗余；对"找信息的人"来说，是浪费。
 * 做法是保守的配额重排：前 10 条每站最多 2 条、前 30 条每站最多 4 条，
 * 被挤下去的条目不是删掉，而是按原顺序接在后面——相关性次序整体不变。 */
typedef struct { Hit h; char site[96]; } HitS;

/* 能不能把 site 放进 outv 的第 out 位：前 10 条按 lim10 限流，前 30 条按 lim30 */
static int div_fits(const HitS *outv, int out, const char *site, int lim10, int lim30) {
    int n10 = 0, n30 = 0;
    for (int k = 0; k < out; k++) {
        if (strcmp(outv[k].site, site)) continue;
        if (k < 10) n10++;
        n30++;
    }
    if (out < 10 && n10 >= lim10) return 0;
    if (out < 30 && n30 >= lim30) return 0;
    return 1;
}

/* 多轮放宽：先严后松。第一轮每站只能 2 条，站点不够多就放宽到 3、4，
   最后实在凑不满才完全不限。被挤下去的条目不会消失，按原顺序接在后面。 */
static void diversify_hits(Db *db, Hit *hits, int nh) {
    if (nh < 6) return;
    HitS *arr = (HitS *)xmalloc(sizeof(HitS) * (size_t)nh);
    for (int i = 0; i < nh; i++) {
        arr[i].h = hits[i];
        DocInfo di;
        doc_get(&db->segs[hits[i].seg], hits[i].local, &di);
        site_of(di.url ? di.url : "", di.urllen, arr[i].site, sizeof(arr[i].site));
    }
    int distinct = 0;
    for (int i = 0; i < nh && distinct < 4; i++) {
        int seen = 0;
        for (int k = 0; k < i; k++) if (!strcmp(arr[k].site, arr[i].site)) { seen = 1; break; }
        if (!seen) distinct++;
    }
    if (distinct < 3) { free(arr); return; }

    HitS *outv = (HitS *)xmalloc(sizeof(HitS) * (size_t)nh);
    unsigned char *pick = (unsigned char *)xmalloc((size_t)nh);
    memset(pick, 0, (size_t)nh);
    int out = 0;

    for (int lim = 2; lim <= 4 && out < 30; lim++) {
        for (int i = 0; i < nh && out < 30; i++) {
            if (pick[i]) continue;
            if (!div_fits(outv, out, arr[i].site, lim, lim + 1)) continue;
            outv[out++] = arr[i];
            pick[i] = 1;
        }
    }
    for (int i = 0; i < nh && out < nh; i++) if (!pick[i]) outv[out++] = arr[i];
    for (int i = 0; i < nh; i++) hits[i] = outv[i].h;
    free(pick);
    free(outv);
    free(arr);
}

static int cmp_hit_score(const void *a, const void *b) {
    const Hit *x = (const Hit *)a, *y = (const Hit *)b;
    return x->score < y->score ? 1 : (x->score > y->score ? -1 : 0);
}

/* 把"这个查询下被点过的结果"往后挪到前面。只在真有点击数据时跑，
   因为每条都要 doc_get 取 URL，没数据时白花 200 次随机读。 */
static void ck_rerank(Db *db, const char *q, Hit *hits, int nh) {
    if (nh <= 0) return;
    int changed = 0;
    for (int i = 0; i < nh; i++) {
        DocInfo di;
        doc_get(&db->segs[hits[i].seg], hits[i].local, &di);
        if (!di.url || !di.urllen) continue;
        char u[2048];
        size_t n = di.urllen < sizeof(u) - 1 ? di.urllen : sizeof(u) - 1;
        memcpy(u, di.url, n);
        u[n] = 0;
        double b = ck_boost(q, u);
        if (b > 0) { hits[i].score += (float)b; changed = 1; }
    }
    if (changed) qsort(hits, (size_t)nh, sizeof(Hit), cmp_hit_score);
}

static void json_search(Db *db, const char *q, int page, int per, int sortby, Buf *out) {
    int want = page * per;
    if (want < 60) want = 60;   /* 多发一些命中给"相关搜索"做统计 */
    if (want > 200) want = 200;
    Hit *hits = NULL;
    int nh = 0, matched = 0;
    double ms = 0;
    QueryTokens qt;
    char err[256];
    SiteCount facets[24];
    int nf = 0;
    memset(facets, 0, sizeof(facets));
    int rc = search_run(db, q, want, &hits, &nh, &matched, &qt, &ms, err, sizeof(err),
                        facets, 24, &nf, sortby);
    if (rc != 0) {
        buf_str(out, "{\"ok\":false,\"error\":");
        buf_json(out, err);
        buf_str(out, "}");
        return;
    }
    /* 命中太少时用同义词兜底重查：中文报道写"大模型"，用户可能搜的是"LLM"。
       只在 <8 条时触发，正常查询完全不受影响。 */
    char expanded[512] = {0};
    if (rc == 0 && matched < 30 && q[0] && !strchr(q, '"') && !strstr(q, "site:") && page == 1) {
        char alts[3][512];
        int na = syn_variants(q, alts, 3);
        for (int k = 0; k < na; k++) {
            Hit *h2 = NULL; int nh2 = 0, m2 = 0; double ms2 = 0;
            QueryTokens qt2; char err2[256];
            SiteCount f2[24]; int nf2 = 0;
            memset(f2, 0, sizeof(f2));
            if (search_run(db, alts[k], want, &h2, &nh2, &m2, &qt2, &ms2, err2, sizeof(err2),
                           f2, 24, &nf2, sortby) == 0) {
                /* 要求"显著更多"才换：11 条 → 13 条不值得牺牲精确性，11 → 130 才值得 */
                if (m2 > matched * 3 && m2 >= 12) {
                    free(hits);
                    hits = h2; nh = nh2; matched = m2; ms += ms2; qt = qt2;
                    snprintf(expanded, sizeof(expanded), "%s", alts[k]);
                    nf = nf2 < 24 ? nf2 : 24;
                    memcpy(facets, f2, sizeof(SiteCount) * (size_t)nf);
                } else free(h2);
            }
        }
    }
    /* 零结果时给出"只差最后一个字"的建议：中文输入法打错字是最常见的空手而归 */
    char dym[3][72];
    int ndym = 0;
    if (rc == 0 && matched == 0 && q[0]) {
        ndym = lex_tail_suggest(q, (int)strlen(q), dym, 3);
        if (!ndym) ndym = dym_from_titles(db, q, dym, 3);
    }
    ck_rerank(db, q, hits, nh);     /* 用户点过的结果优先，其次是转载折叠 */
    nh = near_fold(db, hits, nh);
    diversify_hits(db, hits, nh);
    struct timespec c0, c1;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
    buf_str(out, "{\"ok\":true,\"q\":");
    buf_json(out, q);
    buf_printf(out, ",\"total\":%d,\"took\":%.1f,\"page\":%d,\"per\":%d,\"sites\":%d", matched, ms, page, per, db->nhosts);
    if (expanded[0]) {
        buf_str(out, ",\"expanded\":");
        buf_json(out, expanded);
    }
    if (ndym) {
        buf_str(out, ",\"didyoumean\":[");
        for (int i = 0; i < ndym; i++) {
            buf_str(out, i ? "," : "");
            buf_json(out, dym[i]);
        }
        buf_str(out, "]");
    }
    buf_str(out, ",\"hits\":[");
    int start = (page - 1) * per;
    int emitted = 0;
    for (int i = start; i < nh && emitted < per; i++, emitted++) {
        DocInfo di;
        doc_get(&db->segs[hits[i].seg], hits[i].local, &di);
        char site[192];
        site_of(di.url ? di.url : "", di.urllen, site, sizeof(site));
        Buf sn;
        buf_init(&sn);
        build_snippet(&di, &qt, &sn);
        buf_str(out, emitted ? ",{" : "{");
        buf_str(out, "\"title\":");
        if (di.titlelen) {
            char tb[512];
            uint32_t tl = di.titlelen < sizeof(tb) - 1 ? di.titlelen : sizeof(tb) - 1;
            memcpy(tb, di.title, tl);
            tb[tl] = 0;
            utf8_clean(tb);
            buf_json(out, tb);
        } else buf_str(out, "\"\"");
        buf_str(out, ",\"title_html\":");
        {
            Buf th;
            buf_init(&th);
            build_title_html(&di, &qt, &th);
            buf_jsonn(out, (const char *)th.p, th.len);
            buf_free(&th);
        }
        buf_str(out, ",\"url\":");
        buf_jsonn(out, di.url ? di.url : "", di.urllen);
        buf_str(out, ",\"site\":");
        buf_json(out, site);
        buf_str(out, ",\"snippet\":");
        buf_jsonn(out, (const char *)sn.p, sn.len);
        if (di.date) buf_printf(out, ",\"date\":\"%04u-%02u-%02u\"", di.date / 10000, (di.date / 100) % 100, di.date % 100);
        else buf_str(out, ",\"date\":\"\"");
        buf_printf(out, ",\"score\":%.3f", hits[i].score);
        if (hits[i].dups > 0) buf_printf(out, ",\"dups\":%d", hits[i].dups);
        buf_str(out, "}");
        buf_free(&sn);
        sn.p = NULL;
    }
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
    if (getenv("BW_TIME"))
        fprintf(stderr, "[cpu] search_run 后到摘要完成 %.0fms\n",
                (c1.tv_sec-c0.tv_sec)*1e3+(c1.tv_nsec-c0.tv_nsec)/1e6);
    buf_str(out, "],\"related\":[");
    {
        char rel[8][96];
        int nr = db_related(db, q, hits, nh, rel, 8);
        int first = 1;
        for (int i = 0; i < nr; i++) {
            /* 兜底：非法 utf-8 一律不输出，否则整条 JSON 都解不出来 */
            if (!utf8_ok(rel[i], strlen(rel[i]))) continue;
            buf_str(out, first ? "" : ",");
            first = 0;
            buf_json(out, rel[i]);
        }
    }
    buf_str(out, "],\"facets\":[");
    for (int f = 0; f < nf; f++) {
        if (f) buf_str(out, ",");
        buf_str(out, "{\"site\":");
        buf_json(out, facets[f].host);
        buf_printf(out, ",\"n\":%d}", facets[f].n);
    }
    buf_str(out, "]}");
    free(hits);
}


/* ---------- 网页快照：把库里存的正文原样渲染出来 ----------
 * 用途有两个：① 索引是离线的，站点挂了/删了还能读到当时的内容；
 * ② 用户不想跳走。正文早在抓取时就去过标签，这里只做 HTML 转义。 */
static int find_doc_by_url(Db *db, const char *url, size_t ul, int *seg_i, uint32_t *loc) {
    for (int s = 0; s < db->nseg; s++) {
        Seg *sg = &db->segs[s];
        uint32_t nd = sg->ndocs;
        for (uint32_t i = 0; i < nd; i++) {
            DocInfo di;
            doc_get(sg, i, &di);
            if (di.urllen == ul && di.url && !memcmp(di.url, url, ul)) {
                *seg_i = s;
                *loc = i;
                return 1;
            }
        }
    }
    return 0;
}

static void html_esc(Buf *b, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '<') buf_str(b, "&lt;");
        else if (c == '>') buf_str(b, "&gt;");
        else if (c == '&') buf_str(b, "&amp;");
        else if (c == '"') buf_str(b, "&quot;");
        else buf_byte(b, (uint8_t)c);
    }
}

static void send_snapshot(int fd, Db *db, const char *url, size_t ul) {
    int si = -1;
    uint32_t loc = 0;
    Buf out;
    buf_init(&out);
    if (!find_doc_by_url(db, url, ul, &si, &loc)) {
        buf_str(&out, "<!doctype html><meta charset=utf-8><title>快照不存在</title>"
                      "<body style=\"font:15px/1.7 -apple-system,sans-serif;max-width:680px;margin:80px auto;padding:0 20px\">"
                      "<h2>这个页面不在索引里</h2><p style=\"color:#5f6368\">可能已被去重或正文过短丢弃。</p>"
                      "<p><a href=\"/\">&larr; 回搜索</a></p>");
        send_resp(fd, 404, "text/html; charset=utf-8", out.p, out.len);
        buf_free(&out);
        return;
    }
    DocInfo di;
    doc_get(&db->segs[si], loc, &di);
    buf_str(&out, "<!doctype html><html lang=zh-CN><meta charset=utf-8>");
    buf_str(&out, "<meta name=viewport content=\"width=device-width,initial-scale=1\">");
    buf_str(&out, "<title>");
    html_esc(&out, di.title ? di.title : "", di.titlelen);
    buf_str(&out, " · 快照</title><style>"
                  "body{margin:0;background:#fff;color:#1f2328;font:16px/1.75 -apple-system,BlinkMacSystemFont,'PingFang SC','Microsoft YaHei',sans-serif}"
                  ".bar{background:#fffaf0;border-bottom:1px solid #f3e3bd;padding:10px 20px;font-size:13px;color:#8a6100;display:flex;gap:14px;align-items:center}"
                  ".bar b{font-weight:600}.bar a{color:#8a6100}"
                  "main{max-width:680px;margin:0 auto;padding:32px 20px 80px}"
                  "h1{font-size:26px;line-height:1.35;margin:0 0 10px;font-weight:700}"
                  ".meta{color:#9aa0a6;font-size:12.5px;margin-bottom:22px;word-break:break-all}"
                  ".meta a{color:#0b7a3e;text-decoration:none}"
                  "article{white-space:pre-wrap;font-size:16px;color:#2b3038}"
                  "</style><body><div class=bar><b>BearWeb 离线快照</b>"
                  "<span>这是抓取时的正文，与站点当前内容可能不同</span>"
                  "<a href=\"/\" style=\"margin-left:auto\">&larr; 回搜索</a></div><main><h1>");
    html_esc(&out, di.title ? di.title : "(无标题)", di.titlelen);
    buf_str(&out, "</h1><div class=meta><a href=\"");
    html_esc(&out, di.url, di.urllen);
    buf_str(&out, "\" target=_blank rel=noopener>");
    html_esc(&out, di.url, di.urllen);
    buf_str(&out, "</a>");
    if (di.date) {
        char d[16];
        snprintf(d, sizeof(d), "%04u-%02u-%02u", di.date / 10000, (di.date / 100) % 100, di.date % 100);
        buf_str(&out, " · ");
        buf_str(&out, d);
    }
    buf_str(&out, "</div><article>");
    size_t skip = body_start(&di, 0);
    const char *bp = di.body ? di.body : "";
    size_t bl = di.bodylen;
    if (skip < bl) { bp += skip; bl -= skip; }
    html_esc(&out, bp, bl);
    buf_str(&out, "</article></main>");
    send_resp(fd, 200, "text/html; charset=utf-8", out.p, out.len);
    buf_free(&out);
}


/* ---------- 查询日志与热门搜索 ----------
 * 每次真实查询记一行，主页展示最近若干行里的高频词。
 * 日志是纯文本、追加写，删掉也不影响任何功能（只是热榜会空）。 */
static void log_query(const char *dbroot, const char *q) {
    if (!q || !q[0]) return;
    size_t ql = strlen(q);
    if (ql < 2 || ql > 60) return;                  /* 单字/超长不记，噪声大 */
    if (strstr(q, "site:") || strchr(q, '"')) return; /* 高级语法不进热榜 */
    char p[1200];
    snprintf(p, sizeof(p), "%s/queries.log", dbroot);
    FILE *f = fopen(p, "a");
    if (!f) return;
    char qc[96];
    log_field(q, qc, sizeof(qc));
    fprintf(f, "%ld\t%s\n", (long)time(NULL), qc);
    fclose(f);
}

static void json_hot(const char *dbroot, Buf *out) {
    char p[1200];
    snprintf(p, sizeof(p), "%s/queries.log", dbroot);
    FILE *f = fopen(p, "rb");
    if (!f) { buf_str(out, "{\"ok\":true,\"hot\":[]}"); return; }
    /* 只读文件尾部 128KB：热榜看的是"最近"，历史不必扫 */
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); buf_str(out, "{\"ok\":true,\"hot\":[]}"); return; }
    long sz = ftell(f);
    long from = sz > 131072 ? sz - 131072 : 0;
    fseek(f, from, SEEK_SET);
    char *buf = xmalloc((size_t)(sz - from) + 1);
    size_t n = fread(buf, 1, (size_t)(sz - from), f);
    fclose(f);
    buf[n] = 0;
    if (from > 0) {                                  /* 砍掉不完整的首行 */
        char *nl = strchr(buf, '\n');
        if (nl) memmove(buf, nl + 1, strlen(nl + 1) + 1);
    }
    enum { MAXK = 64 };
    char keys[MAXK][64];
    int cnt[MAXK];
    int nk = 0;
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        const char *q = tab + 1;
        if (!q[0] || strlen(q) >= 60) continue;
        int found = -1;
        for (int i = 0; i < nk; i++) if (!strcmp(keys[i], q)) { found = i; break; }
        if (found >= 0) cnt[found]++;
        else if (nk < MAXK) {
            snprintf(keys[nk], sizeof(keys[nk]), "%s", q);
            cnt[nk++] = 1;
        }
    }
    free(buf);
    /* 简单选择排序取前 8（64 个元素，够用） */
    buf_str(out, "{\"ok\":true,\"hot\":[");
    for (int k = 0; k < 8; k++) {
        int best = -1;
        for (int i = 0; i < nk; i++)
            if (cnt[i] > 0 && (best < 0 || cnt[i] > cnt[best])) best = i;
        if (best < 0) break;
        if (k) buf_str(out, ",");
        buf_str(out, "{\"q\":");
        buf_json(out, keys[best]);
        buf_str(out, ",\"n\":");
        buf_printf(out, "%d", cnt[best]);
        buf_str(out, "}");
        cnt[best] = 0;
    }
    buf_str(out, "]}");
}

static void json_stats(Db *db, Buf *out) {
    uint64_t terms = 0;
    for (int i = 0; i < db->nseg; i++) terms += db->segs[i].nterms;
    buf_printf(out, "{\"ok\":true,\"docs\":%llu,\"terms\":%llu,\"segs\":%d,\"sites\":%d,\"db\":",
               (unsigned long long)db->ndocs, (unsigned long long)terms, db->nseg, db->nhosts);
    buf_json(out, db->root);
    buf_str(out, ",\"version\":");
    buf_json(out, BW_VERSION);
    buf_str(out, "}");
}

static Db *g_serv_db;

/* 每个连接一个线程：单线程 accept + 串行处理时，一个 300ms 的查询会把
   同页面上并发的 suggest / hot / live 请求全堵住。检索本身是只读 mmap，
   共享 Db 是安全的；有状态的只有查询缓存和几个计数器，各自加锁。 */
typedef struct { int fd; } ConnArg;


/* 错字建议（第二层）：词典里没有"大模型"这种新词，所以不能只查词表。
   换成从库内标题里找：把查询去掉最后一个汉字当前缀（"大模形"→"大模"），
   用这个前缀正常召回几十条，再看这些标题里"前缀 + 一个字"的 3 字串哪个最常见。
   好处是候选天然是库里真实用过的说法。 */
/* 候选与查询"只差一个字"（逐汉字比较，汉字 3 字节） */
static int one_char_diff(const char *a, const char *b, size_t len) {
    int diff = 0;
    for (size_t i = 0; i + 3 <= len; i += 3)
        if (memcmp(a + i, b + i, 3)) diff++;
    return diff <= 1;
}

static int dym_from_titles(Db *db, const char *q, char out[][72], int maxn) {
    size_t ql = strlen(q);
    if (ql < 9 || ql > 60 || ql % 3) return 0;

    char cand[24][72];
    int cnt[24];
    int nc = 0;
    /* 两轮扫描：先按"去掉最后一个字"的前缀找（错在词尾，最常见），
       4 字以上的再按"前两个字"扫一遍（错在中间，如"人工只能"→"人工智能"）。 */
    size_t pres[2][3] = { { ql - 3, 0 }, { 6, 0 } };
    int npre = ql >= 12 ? 2 : 1;
    for (int r = 0; r < npre; r++) {
        size_t pl = pres[r][0];
        if (r == 1 && pl >= ql) continue;
        char pre[64];
        if (pl >= sizeof(pre)) continue;
        memcpy(pre, q, pl);
        pre[pl] = 0;

        Hit *h = NULL;
        int nh = 0, matched = 0, nf = 0;
        double ms = 0;
        QueryTokens qt;
        char err[128];
        SiteCount f[4];
        memset(f, 0, sizeof(f));
        if (search_run(db, pre, 40, &h, &nh, &matched, &qt, &ms, err, sizeof(err), f, 4, &nf, 0) != 0) continue;
        if (getenv("BW_DEBUG_DYM"))
            fprintf(stderr, "[dym] q=%s pre=%s hits=%d\n", q, pre, nh);
        for (int i = 0; i < nh && i < 40; i++) {
            DocInfo di;
            doc_get(&db->segs[h[i].seg], h[i].local, &di);
            if (!di.title || di.titlelen < ql) continue;
            for (size_t k = 0; k + ql <= di.titlelen; k++) {
                if (memcmp(di.title + k, pre, pl)) continue;
                char c[72];
                memcpy(c, di.title + k, ql);
                c[ql] = 0;
                if (!strcmp(c, q)) continue;
                if (!one_char_diff(c, q, ql)) continue;
                /* 候选必须是完整的汉字，别把标点拼进来 */
                int clean = 1;
                for (size_t z = 0; z < ql; z += 3) {
                    unsigned cp = (((unsigned)(unsigned char)c[z] & 0x0F) << 12) |
                                  (((unsigned)(unsigned char)c[z+1] & 0x3F) << 6) |
                                  ((unsigned)(unsigned char)c[z+2] & 0x3F);
                    if (cp < 0x4E00 || cp > 0x9FFF) { clean = 0; break; }
                }
                if (!clean) continue;
                int got = -1;
                for (int z = 0; z < nc; z++) if (!strcmp(cand[z], c)) { got = z; break; }
                if (got >= 0) cnt[got]++;
                else if (nc < 24) { memcpy(cand[nc], c, ql + 1); cnt[nc++] = 1; }
            }
        }
        free(h);
    }
    int n = 0;
    while (n < maxn && n < nc) {
        int best = -1;
        for (int z = 0; z < nc; z++) if (cnt[z] > 0 && (best < 0 || cnt[z] > cnt[best])) best = z;
        if (best < 0) break;
        snprintf(out[n], 72, "%s", cand[best]);
        cnt[best] = 0;
        n++;
    }
    return n;
}

static void handle_conn(Db *db, int fd);

static void *conn_thread(void *arg) {
    ConnArg *ca = (ConnArg *)arg;
    handle_conn(g_serv_db, ca->fd);
    free(ca);
    return NULL;
}

static void handle_conn(Db *db, int fd) {
        struct timeval tv = { 10, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        char req[16384];
        size_t got = 0;
        while (got + 1 < sizeof(req)) {
            ssize_t r = recv(fd, req + got, sizeof(req) - 1 - got, 0);
            if (r <= 0) break;
            got += (size_t)r;
            req[got] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        }
        req[got] = 0;
        if (!got) { close(fd); return; }

        char method[16] = "", target[4096] = "";
        if (sscanf(req, "%15s %4095s", method, target) != 2 || strcmp(method, "GET") != 0) {
            send_resp(fd, 400, "text/plain; charset=utf-8", "bad request", 11);
            close(fd);
            return;
        }
        t_client_gz = 0;
        {
            const char *ae = strcasestr(req, "accept-encoding:");
            if (ae && strcasestr(ae, "gzip")) t_client_gz = 1;
        }
        char *qm = strchr(target, '?');
        char query[2048] = "";
        if (qm) { snprintf(query, sizeof(query), "%s", qm + 1); *qm = 0; }

        if (!strcmp(target, "/") || !strcmp(target, "/index.html")) {
            send_resp(fd, 200, "text/html; charset=utf-8", UI_HTML_DATA, UI_HTML_LEN);
        } else if (!strcmp(target, "/api/search")) {
            char q[1024], ps[16], so[16];
            get_param(query, "q", q, sizeof(q));
            get_param(query, "p", ps, sizeof(ps));
            get_param(query, "sort", so, sizeof(so));
            char ds[16];
            get_param(query, "d", ds, sizeof(ds));
            g_date_days = ds[0] ? atoi(ds) : 0;
            char fr[8];
            get_param(query, "fresh", fr, sizeof(fr));
            g_fresh = fr[0] ? atoi(fr) : 1;
            if (g_date_days < 0) g_date_days = 0;
            if (g_date_days > 3650) g_date_days = 3650;
            int sortby = (so[0] == 't' || so[0] == 'T') ? 1 : 0;
            int page = ps[0] ? atoi(ps) : 1;
            if (page < 1) page = 1;
            if (page > 10) page = 10;
            char key[1200];
            snprintf(key, sizeof(key), "%s|%d|%d|%d|%d", q, page, sortby, g_date_days, g_fresh);
            Buf out;
            buf_init(&out);
            log_query(db->root, q);
            if (!qc_get(key, &out)) {
                Buf fresh;
                buf_init(&fresh);
                json_search(db, q, page, 10, sortby, &fresh);
                qc_put(key, &fresh);
                buf_add(&out, fresh.p, fresh.len);
                buf_free(&fresh);
            }
            send_resp(fd, 200, "application/json; charset=utf-8", out.p, out.len);
            buf_free(&out);
        } else if (!strcmp(target, "/api/click")) {
            char q[1024], u[1100];
            get_param(query, "q", q, sizeof(q));
            get_param(query, "u", u, sizeof(u));
            click_add(db->root, q, u);
            send_resp(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        } else if (!strcmp(target, "/api/live")) {
            int lv_fd = fd;               /* 交出去以后主循环不管这个 fd 了 */
            fd = -1;
            char q[1024], ns[16];
            get_param(query, "q", q, sizeof(q));
            get_param(query, "n", ns, sizeof(ns));
            int n = ns[0] ? atoi(ns) : 3;
            if (n < 1) n = 1;
            if (n > 6) n = 6;
            if (!q[0]) {
                send_resp(lv_fd, 200, "application/json; charset=utf-8", "{\"ok\":true,\"hits\":[]}", 23);
                close(lv_fd);
                return;
            }
            lv_handle(lv_fd, q, n);
            return;                     /* 不要走到末尾的 close(fd) */
        } else if (!strcmp(target, "/api/suggest")) {
            char q[1024];
            get_param(query, "q", q, sizeof(q));
            char sug[8][128];
            int n = db_suggest(db, q, sug, 6);
            Buf out;
            buf_init(&out);
            buf_str(&out, "{\"ok\":true,\"sug\":[");
            for (int i = 0; i < n; i++) {
                if (i) buf_str(&out, ",");
                buf_json(&out, sug[i]);
            }
            buf_str(&out, "]}");
            send_resp(fd, 200, "application/json; charset=utf-8", out.p, out.len);
            buf_free(&out);
        } else if (!strcmp(target, "/api/stats")) {
            Buf out;
            buf_init(&out);
            json_stats(db, &out);
            send_resp(fd, 200, "application/json; charset=utf-8", out.p, out.len);
            buf_free(&out);
        } else if (!strcmp(target, "/api/hot")) {
            Buf out;
            buf_init(&out);
            json_hot(db->root, &out);
            send_resp(fd, 200, "application/json; charset=utf-8", out.p, out.len);
            buf_free(&out);
        } else if (!strcmp(target, "/snap")) {
            char u[1024];
            get_param(query, "u", u, sizeof(u));
            if (!u[0]) { send_resp(fd, 404, "text/plain; charset=utf-8", "no url", 6); }
            else send_snapshot(fd, db, u, strlen(u));
        } else if (!strcmp(target, "/manifest.webmanifest")) {
            send_resp(fd, 200, "application/manifest+json; charset=utf-8", PWA_MANIFEST, strlen(PWA_MANIFEST));
        } else if (!strcmp(target, "/sw.js")) {
            send_resp(fd, 200, "application/javascript; charset=utf-8", PWA_SW, strlen(PWA_SW));
        } else if (!strcmp(target, "/icon.svg")) {
            send_resp(fd, 200, "image/svg+xml; charset=utf-8", PWA_ICON, strlen(PWA_ICON));
        } else if (!strcmp(target, "/favicon.ico")) {
            send_resp(fd, 200, "image/x-icon", "", 0);
        } else {
            send_resp(fd, 404, "text/plain; charset=utf-8", "not found", 9);
        }
        if (fd >= 0) close(fd);

}

int cmd_serve(const char *dbdir, int port, const char *bindaddr) {
    struct timespec t_boot, t_open;
    clock_gettime(CLOCK_REALTIME, &t_boot);
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在: %s\n", dbdir); return 1; }
    db_open_extras(&db);
    if (port < 1 || port > 65535) { fprintf(stderr, "端口需在 1..65535，收到：%d\n", port); return 1; }
    clock_gettime(CLOCK_REALTIME, &t_open);
    click_load(dbdir);
    db_siteidx_init(&db);
    if (near_load(dbdir)) fprintf(stderr, "近重复指纹已加载：%s/near.dat\n", dbdir);
    else fprintf(stderr, "提示：没有 near.dat，转载折叠关闭（跑 bearweb neardup）\n");
    signal(SIGPIPE, SIG_IGN);
    /* 预热放在后台线程，不挡住 accept */
    {
        pthread_t wt;
        if (pthread_create(&wt, NULL, (void *(*)(void *))db_warmup_thead, &db) == 0)
            pthread_detach(wt);
    }

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, bindaddr, &addr.sin_addr) != 1) addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); close(ls); return 1; }
    listen(ls, 64);
    printf("BearWeb 已启动: http://%s:%d\n", bindaddr, port);
    printf("索引: %s  网页: %llu  段: %d\n", dbdir, (unsigned long long)db.ndocs, db.nseg);
    printf("索引装载: %ld ms（%d 段并行 mmap）\n",
           (long)((t_open.tv_sec - t_boot.tv_sec) * 1000 + (t_open.tv_nsec - t_boot.tv_nsec) / 1000000), db.nseg);
    fflush(stdout);

    g_serv_db = &db;

    for (;;) {
        struct sockaddr_in cli;
        socklen_t cl = sizeof(cli);
        int fd = accept(ls, (struct sockaddr *)&cli, &cl);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        ConnArg *ca = (ConnArg *)xmalloc(sizeof(ConnArg));
        ca->fd = fd;
        pthread_t th;
        if (pthread_create(&th, NULL, conn_thread, ca) == 0) pthread_detach(th);
        else { handle_conn(&db, fd); free(ca); }
    }
    close(ls);
    db_close(&db);
    return 0;
}
