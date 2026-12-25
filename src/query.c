#include "common.h"

/* ================= db ================= */
static void *map_ro(const char *path, size_t *len) {
    *len = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) { close(fd); return NULL; }
    void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    *len = (size_t)st.st_size;
    return p;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
typedef struct { float sc; uint32_t g; } SGItem;
static int cmp_sg(const void *a, const void *b) {
    const SGItem *x = (const SGItem *)a, *y = (const SGItem *)b;
    if (x->sc < y->sc) return 1;
    if (x->sc > y->sc) return -1;
    return (x->g < y->g) ? -1 : (x->g > y->g);
}
static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}
static int cmp_hit(const void *a, const void *b) {
    const Hit *x = (const Hit *)a, *y = (const Hit *)b;
    return x->score < y->score ? 1 : (x->score > y->score ? -1 : 0);
}


/* ================= 锚文本 / 链接权重 ================= */
int anchor_load(AnchorDb *a, const char *dir) {
    memset(a, 0, sizeof(*a));
    char p[1300];
    snprintf(p, sizeof(p), "%s/anchor.dat", dir);
    int fd = open(p, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 16) { close(fd); return 0; }
    const uint8_t *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) { close(fd); return 0; }
    size_t n = (size_t)st.st_size;
    size_t off = 0;
    size_t cap = 1 << 12;
    a->ents = xmalloc(sizeof(AnchorEnt) * cap);
    /* 索引表按文件大小估算，装得下且留一倍余量，避免表满后死循环 */
    size_t est = n / 16 + 1024;
    size_t ic = 1 << 15;
    while (ic < est * 2 && ic < (1u << 24)) ic <<= 1;
    a->icap = ic;
    a->idx = xmalloc(sizeof(size_t) * a->icap);
    memset(a->idx, 0, sizeof(size_t) * a->icap);
    while (off + 16 <= n) {
        uint64_t h; uint32_t one, len;
        memcpy(&h, m + off, 8);
        memcpy(&one, m + off + 8, 4);
        memcpy(&len, m + off + 12, 4);
        off += 16;
        if (len > 400 || off + len > n) break;
        if (!h) h = 1;
        size_t k = (size_t)(h & (a->icap - 1));
        size_t found = 0;
        size_t guard = 0;
        while (a->idx[k] && guard++ < a->icap) {
            AnchorEnt *e = &a->ents[a->idx[k] - 1];
            if (e->hash == h) { found = a->idx[k]; break; }
            k = (k + 1) & (a->icap - 1);
        }
        if (!found) {
            if (a->n == cap) { cap *= 2; a->ents = xrealloc(a->ents, sizeof(AnchorEnt) * cap); }
            AnchorEnt *e = &a->ents[a->n++];
            e->hash = h; e->indeg = 0; e->text = NULL; e->tlen = 0;
            size_t kk = (size_t)(h & (a->icap - 1));
            size_t g2 = 0;
            while (a->idx[kk] && g2++ < a->icap) kk = (kk + 1) & (a->icap - 1);
            a->idx[kk] = a->n;
            found = a->n;
        }
        AnchorEnt *e = &a->ents[found - 1];
        e->indeg += one;
        if (e->tlen < 300 && len) {
            size_t add = len < 300 - e->tlen ? len : 300 - e->tlen;
            if (!e->text) { e->text = xmalloc(320); e->text[0] = 0; }
            if (e->tlen && e->tlen + add + 2 < 320) e->text[e->tlen++] = ' ';
            if (e->tlen + add > 300) add = 300 - e->tlen;
            memcpy(e->text + e->tlen, m + off, add);
            e->tlen += (uint32_t)add;
            e->text[e->tlen] = 0;
        }
        off += len;
    }
    munmap((void *)m, n);
    close(fd);
    return 0;
}

const AnchorEnt *anchor_find(const AnchorDb *a, uint64_t h) {
    if (!a || !a->idx) return NULL;
    if (!h) h = 1;
    size_t k = (size_t)(h & (a->icap - 1));
    size_t guard = 0;
    while (a->idx[k] && guard++ < a->icap) {
        const AnchorEnt *e = &a->ents[a->idx[k] - 1];
        if (e->hash == h) return e;
        k = (k + 1) & (a->icap - 1);
    }
    return NULL;
}

void anchor_free(AnchorDb *a) {
    if (!a->ents) return;
    for (size_t i = 0; i < a->n; i++) free(a->ents[i].text);
    free(a->ents);
    free(a->idx);
    memset(a, 0, sizeof(*a));
}

static int g_warm_done = 0;

/* 后台预热：把每个段的 terms.dat / post.dat 顺序读一遍，灌进页缓存。
   查询要对 1,044 个段各做一次二分查找，冷启动时全是网络盘缺页，第一条查询 4 秒；
   顺序预读一遍（773MB terms + 148MB post）后降到 50ms 内。 */
typedef struct { Db *db; int lo, hi; } WarmJob;

static void warm_range(Db *db, int lo, int hi) {
    static __thread unsigned char buf[256 * 1024];
    for (int i = lo; i < hi; i++) {
        Seg *s = &db->segs[i];
        if (s->terms && s->terms_len) madvise((void *)s->terms, s->terms_len, MADV_WILLNEED);
        if (s->post && s->post_len) madvise((void *)s->post, s->post_len, MADV_WILLNEED);
        for (int k = 0; k < 2; k++) {
            const unsigned char *m = k ? s->post : s->terms;
            size_t len = k ? s->post_len : s->terms_len;
            if (!m || !len) continue;
            for (size_t off = 0; off < len; off += sizeof(buf)) {
                size_t n = len - off < sizeof(buf) ? len - off : sizeof(buf);
                memcpy(buf, m + off, n);
            }
        }
        /* docs/strs 很小，但检索时按文档随机命中，缺页一次就是一次远程往返 */
        if (s->docs && s->docs_len) {
            madvise((void *)s->docs, s->docs_len, MADV_WILLNEED);
            for (size_t off = 0; off < s->docs_len; off += 4096) memcpy(buf, s->docs + off, 1);
        }
        if (s->strs && s->strs_len) {
            madvise((void *)s->strs, s->strs_len, MADV_WILLNEED);
            for (size_t off = 0; off < s->strs_len; off += 4096) memcpy(buf, s->strs + off, 1);
        }
        /* 正文是最大的一块（AI 库约 280MB），摘要只在最后一段读它。
           不预热的话，检索 50ms、摘要却要几百毫秒，用户感知到的就是"有的词快有的词慢"。 */
        if (s->body && s->body_len) {
            madvise((void *)s->body, s->body_len, MADV_WILLNEED);
            for (size_t off = 0; off < s->body_len; off += sizeof(buf)) {
                size_t n = s->body_len - off < sizeof(buf) ? s->body_len - off : sizeof(buf);
                memcpy(buf, s->body + off, n);
            }
        }
    }
}

static void *warm_thread(void *arg) {
    WarmJob *j = (WarmJob *)arg;
    warm_range(j->db, j->lo, j->hi);
    return NULL;
}

void db_warmup(Db *db) {
    if (!db || !db->segs || db->nseg <= 0) return;
    /* 分段之间互不依赖，4 条线程一起把页缓存灌满：串行读 773MB 要 4~5 秒，
       并行后压在网络盘带宽上，冷启动的第一条查询能快一大截 */
    int nth = db->nseg < 4 ? db->nseg : 4;
    pthread_t th[4];
    WarmJob jobs[4];
    int made = 0;
    for (int t = 0; t < nth; t++) {
        jobs[t].db = db;
        jobs[t].lo = (int)((long long)db->nseg * t / nth);
        jobs[t].hi = (int)((long long)db->nseg * (t + 1) / nth);
        if (pthread_create(&th[t], NULL, warm_thread, &jobs[t]) == 0) made++;
        else { warm_range(db, jobs[t].lo, jobs[t].hi); th[t] = 0; }
    }
    for (int t = 0; t < nth; t++) if (th[t]) pthread_join(th[t], NULL);
    (void)made;
    __atomic_store_n(&g_warm_done, 1, __ATOMIC_RELAXED);
}


/* 打开一个段：读 seg.meta + mmap 五个文件。抽成独立函数是为了能并行跑——
 * 1060 段 × 5 文件 = 5300 次 open，网络盘上每次约 1ms，串行就是 6 秒起步。 */
static int seg_load(const char *dir, const char *name, Seg *s) {
    memset(s, 0, sizeof(*s));
    snprintf(s->dir, sizeof(s->dir), "%s/%s", dir, name);
    char p[1300];
    snprintf(p, sizeof(p), "%s/seg.meta", s->dir);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        unsigned v;
        double dv;
        if (sscanf(line, "docs=%u", &v) == 1) s->ndocs = v;
        else if (sscanf(line, "base=%u", &v) == 1) s->base = v;
        else if (sscanf(line, "terms=%u", &v) == 1) s->nterms = v;
        else if (sscanf(line, "avgdl=%lf", &dv) == 1) s->avgdl = dv;
    }
    fclose(f);
    size_t len = 0;
    snprintf(p, sizeof(p), "%s/terms.dat", s->dir); s->terms = map_ro(p, &len); s->terms_len = len;
    snprintf(p, sizeof(p), "%s/post.dat", s->dir); s->post = map_ro(p, &len); s->post_len = len;
    snprintf(p, sizeof(p), "%s/docs.dat", s->dir); s->docs = map_ro(p, &len); s->docs_len = len;
    snprintf(p, sizeof(p), "%s/strs.dat", s->dir); s->strs = map_ro(p, &len); s->strs_len = len;
    snprintf(p, sizeof(p), "%s/body.dat", s->dir); s->body = map_ro(p, &len); s->body_len = len;
    if (!s->terms || s->terms_len < 16 || !s->docs || !s->strs) return 0;
    uint32_t magic = 0;
    memcpy(&magic, s->terms, 4);
    if (magic != TERM_MAGIC) return 0;
    uint64_t recs_off = 0;
    memcpy(&recs_off, s->terms + 8, 8);
    if (recs_off >= s->terms_len) return 0;
    s->offs = (const uint64_t *)(s->terms + 16);
    return 1;
}

typedef struct {
    const char *dir;
    char **names;
    Seg *out;
    int n;
    int *next;
    pthread_mutex_t mu;
} SegPool;

static void *seg_worker(void *arg) {
    SegPool *pool = (SegPool *)arg;
    for (;;) {
        pthread_mutex_lock(&pool->mu);
        int i = (*pool->next)++;
        pthread_mutex_unlock(&pool->mu);
        if (i >= pool->n) break;
        pool->out[i].magic_ok = seg_load(pool->dir, pool->names[i], &pool->out[i]) ? 1 : 0;
    }
    return NULL;
}

int db_open(Db *db, const char *dir) {
    memset(db, 0, sizeof(*db));
    snprintf(db->root, sizeof(db->root), "%s", dir);
    DIR *d = opendir(dir);
    if (!d) return -1;
    char *names[8192];
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < 8192) {
        if (strncmp(de->d_name, "seg", 3) != 0) continue;
        names[n++] = xstrdup(de->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof(char *), cmp_str);
    /* 并行打开：段彼此独立，8 个线程各领一段，谁先做完谁领下一段。
       实测 6.4s → 1.8s，瓶颈从 CPU 变成了网络盘的 open 延迟。 */
    Seg *tmps = xmalloc(sizeof(Seg) * (size_t)(n ? n : 1));
    memset(tmps, 0, sizeof(Seg) * (size_t)(n ? n : 1));
    int next = 0;
    SegPool pool;
    pool.dir = dir;
    pool.names = names;
    pool.out = tmps;
    pool.n = n;
    pool.next = &next;
    pthread_mutex_init(&pool.mu, NULL);
    int nth = 8;
    if (nth > n) nth = n;
    pthread_t th[8];
    int made = 0;
    for (int t = 0; t < nth; t++)
        if (pthread_create(&th[t], NULL, seg_worker, &pool) == 0) made++;
        else th[t] = 0;
    for (int t = 0; t < nth; t++)
        if (th[t]) pthread_join(th[t], NULL);
    pthread_mutex_destroy(&pool.mu);

    db->segs = xmalloc(sizeof(Seg) * (size_t)(n ? n : 1));
    uint64_t dlsum = 0;
    for (int i = 0; i < n; i++) {
        if (!tmps[i].magic_ok) continue;
        Seg s = tmps[i];
        s.magic_ok = 0;
        db->segs[db->nseg++] = s;
        dlsum += (uint64_t)(s.avgdl * (double)s.ndocs);
        db->ndocs += s.ndocs;
    }
    free(tmps);
    for (int i = 0; i < n; i++) free(names[i]);
    db->avgdl = db->ndocs ? (double)dlsum / (double)db->ndocs : 1.0;
    if (db->avgdl <= 0) db->avgdl = 1.0;

    anchor_load(&db->anchors, dir);
    db->titles = NULL;
    db->titlelens = NULL;
    db->ntitles = 0;
    db->nhosts = 0;
    return 0;
}

/* 标题建议表与站点数要扫描全库文档；一次性 CLI 检索不需要，延迟到服务端/交互模式再建。 */
void db_open_extras(Db *db) {
    if (!db || db->titles) return;
    db->titles = xmalloc(sizeof(char *) * (db->ndocs ? db->ndocs : 1));
    db->titlelens = xmalloc(sizeof(uint32_t) * (db->ndocs ? db->ndocs : 1));
    db->ntitles = 0;
    db->nhosts = 0;
    static char hosts[4096][128];
    for (int i = 0; i < db->nseg; i++) {
        Seg *sg = &db->segs[i];
        for (uint32_t k = 0; k < sg->ndocs; k++) {
            DocInfo di;
            doc_get(sg, k, &di);
            if (di.title && di.titlelen >= 4) {
                db->titles[db->ntitles] = di.title;
                db->titlelens[db->ntitles] = di.titlelen;
                db->ntitles++;
            }
            if (!di.url || !di.urllen) continue;
            char hbuf[128];
            if (url_host_of_len(di.url, di.urllen, hbuf, sizeof(hbuf)) != 0) continue;
            int found = 0;
            for (int h = 0; h < db->nhosts; h++) if (!strcmp(hosts[h], hbuf)) { found = 1; break; }
            if (!found && db->nhosts < 4096) { snprintf(hosts[db->nhosts], 128, "%s", hbuf); db->nhosts++; }
        }
    }
}

void db_close(Db *db) {
    anchor_free(&db->anchors);
    free(db->titles);
    free(db->titlelens);
    for (int i = 0; i < db->nseg; i++) {
        Seg *s = &db->segs[i];
        if (s->terms) munmap((void *)s->terms, s->terms_len);
        if (s->post) munmap((void *)s->post, s->post_len);
        if (s->docs) munmap((void *)s->docs, s->docs_len);
        if (s->strs) munmap((void *)s->strs, s->strs_len);
        if (s->body) munmap((void *)s->body, s->body_len);
    }
    free(db->segs);
    db->segs = NULL;
    db->nseg = 0;
}

void doc_get(const Seg *s, uint32_t local, DocInfo *di) {
    memset(di, 0, sizeof(*di));
    if ((size_t)(local + 1) * DOCREC > s->docs_len) return;
    const uint8_t *rec = s->docs + (size_t)local * DOCREC;
    uint64_t titleoff = 0, urloff = 0, textoff = 0;
    uint32_t titlelen = 0, urllen = 0, textlen = 0;
    memcpy(&titlelen, rec + 4, 4);
    memcpy(&titleoff, rec + 8, 8);
    memcpy(&urllen, rec + 16, 4);
    memcpy(&urloff, rec + 24, 8);
    memcpy(&textlen, rec + 32, 4);
    memcpy(&textoff, rec + 40, 8);
    memcpy(&di->fetched, rec + 48, 8);
    memcpy(&di->flags, rec + 20, 4);
    memcpy(&di->date, rec + 36, 4);
    if (titleoff + titlelen <= s->strs_len) { di->title = (const char *)s->strs + titleoff; di->titlelen = titlelen; }
    if (urloff + urllen <= s->strs_len) { di->url = (const char *)s->strs + urloff; di->urllen = urllen; }
    if (textoff + textlen <= s->body_len) { di->body = (const char *)s->body + textoff; di->bodylen = textlen; }
}

static int seg_find(const Seg *s, const char *t, uint16_t len, uint32_t *df, uint64_t *poff, uint32_t *plen) {
    uint32_t lo = 0, hi = s->nterms;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const uint8_t *rec = s->terms + s->offs[mid];
        uint16_t tl;
        memcpy(&tl, rec, 2);
        const char *tt = (const char *)rec + 2;
        int c = memcmp(tt, t, (size_t)(tl < len ? tl : len));
        if (!c) c = (int)tl - (int)len;
        if (c < 0) lo = mid + 1;
        else if (c > 0) hi = mid;
        else {
            memcpy(df, rec + 2 + tl, 4);
            memcpy(poff, rec + 2 + tl + 4, 8);
            memcpy(plen, rec + 2 + tl + 12, 4);
            return 1;
        }
    }
    return 0;
}

/* ================= parse ================= */
typedef struct { char t[80]; uint16_t len; int kind; } QTok;
typedef struct {
    QTok tk[96];
    int ntk;
    char phrase[256];
    char phrase_ns[256];      /* 去掉空格后的短语："多模态 对齐" 也能命中 "多模态对齐" */
    int has_phrase;
    char site[128];
} QP;

struct QPCtx { QP *qp; int kind; };

static void qp_add(QP *qp, const char *t, uint16_t len, int kind) {
    if (!len || len > 64) return;
    for (int i = 0; i < qp->ntk; i++)
        if (qp->tk[i].len == len && !memcmp(qp->tk[i].t, t, len)) {
            if (kind == 1) qp->tk[i].kind = 1;
            if (kind == 2) qp->tk[i].kind = 2;
            return;
        }
    if (qp->ntk >= 96) return;
    QTok *k = &qp->tk[qp->ntk++];
    memcpy(k->t, t, len);
    k->t[len] = 0;
    k->len = len;
    k->kind = kind;
}
static void qp_cb(void *ctx, const char *term, uint32_t len) {
    struct QPCtx *c = (struct QPCtx *)ctx;
    qp_add(c->qp, term, (uint16_t)len, c->kind);
}

/* site 匹配规则集中在 url.c，CLI、站点索引和离线 JS 保持同一套边界语义。 */

/* `site:` 后面允许直接粘浏览器地址栏的 URL：离线版早就剥了 scheme/路径，
   CLI 原来原样比较导致 `site:qbitai.com/`、`site:https://www.qbitai.com/` 全 0 条。 */
static void site_norm(const char *src, char *dst, size_t cap) {
    if (!strncasecmp(src, "https://", 8)) src += 8;
    else if (!strncasecmp(src, "http://", 7)) src += 7;
    size_t n = 0;
    while (src[n] && src[n] != '/' && src[n] != '?' && src[n] != '#' && n + 1 < cap) {
        dst[n] = (char)tolower((unsigned char)src[n]);
        n++;
    }
    dst[n] = 0;
    if (!strncasecmp(dst, "www.", 4) && strlen(dst) > 4) memmove(dst, dst + 4, strlen(dst + 4) + 1);
}

static void parse_query(const char *query, QP *qp) {
    memset(qp, 0, sizeof(*qp));
    const char *p = query;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char tok[512];
        size_t tn = 0;
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && tn + 1 < sizeof(tok)) tok[tn++] = *p++;
            if (*p == '"') p++;
            tok[tn] = 0;
            if (tn) {
                size_t ql = tn;
                if (ql >= sizeof(qp->phrase)) ql = sizeof(qp->phrase) - 1;
                memcpy(qp->phrase, tok, ql);
                qp->phrase[ql] = 0;
                qp->has_phrase = 1;
                {
                    size_t k = 0;
                    for (const char *c = tok; *c && k + 1 < sizeof(qp->phrase_ns); c++)
                        if (*c != ' ' && *c != '\t') qp->phrase_ns[k++] = *c;
                    qp->phrase_ns[k] = 0;
                }
                struct QPCtx cc = { qp, 1 };
                tokenize_query(tok, tn, qp_cb, &cc, NULL);
            }
            continue;
        }
        while (*p && *p != ' ' && *p != '\t' && tn + 1 < sizeof(tok)) tok[tn++] = *p++;
        tok[tn] = 0;
        if (!tn) continue;
        int kind = 0;
        const char *body = tok;
        if (tok[0] == '-' && tok[1]) { kind = 2; body = tok + 1; }
        else if (tok[0] == '+' && tok[1]) { kind = 1; body = tok + 1; }
        if (!strncasecmp(body, "site:", 5)) { site_norm(body + 5, qp->site, sizeof(qp->site)); continue; }
        struct QPCtx cc = { qp, kind };
        tokenize_query(body, strlen(body), qp_cb, &cc, NULL);
    }

    /* 无空格、无语法符号的纯中文串（>=3 字）自动按短语验证。
       中文二元组召回会把"熊出没"拆成"熊出""出没"，于是含"出没"的文章全被捞进来；
       "大模形"也同样靠"大模"命中一堆"大规模"的文章。整串验证能挡住这类误召回。 */
    if (!qp->has_phrase && query[0] && !strpbrk(query, " \t\"+-") && !strstr(query, "site:")) {
        const unsigned char *pp = (const unsigned char *)query;
        size_t qlen = strlen(query);
        size_t pi = 0;
        int chars = 0, okc = 1;
        while (pi < qlen) {
            if (pi + 2 < qlen && (pp[pi] & 0xF0) == 0xE0) {
                unsigned cp = ((unsigned)(pp[pi] & 0x0F) << 12) | ((unsigned)(pp[pi+1] & 0x3F) << 6) | (unsigned)(pp[pi+2] & 0x3F);
                if (cp < 0x4E00 || cp > 0x9FFF) { okc = 0; break; }
                pi += 3; chars++;
            } else { okc = 0; break; }
        }
        if (okc && chars >= 3) {
            size_t ql = strlen(query);
            if (ql >= sizeof(qp->phrase)) ql = sizeof(qp->phrase) - 1;
            memcpy(qp->phrase, query, ql);
            qp->phrase[ql] = 0;
            qp->has_phrase = 1;
        }
    }
}

/* ================= acc ================= */
typedef struct {
    uint32_t *keys;
    float *sc;
    uint64_t *mask;
    size_t cap, n;
} Acc;

static void acc_init(Acc *a, size_t cap) {
    a->cap = cap; a->n = 0;
    a->keys = xmalloc(cap * sizeof(uint32_t));
    a->sc = xmalloc(cap * sizeof(float));
    a->mask = xmalloc(cap * sizeof(uint64_t));
    memset(a->keys, 0, cap * sizeof(uint32_t));
    memset(a->mask, 0, cap * sizeof(uint64_t));
}
static void acc_grow(Acc *a) {
    size_t ncap = a->cap * 2;
    uint32_t *nk = xmalloc(ncap * sizeof(uint32_t));
    float *ns = xmalloc(ncap * sizeof(float));
    uint64_t *nm = xmalloc(ncap * sizeof(uint64_t));
    memset(nk, 0, ncap * sizeof(uint32_t));
    memset(nm, 0, ncap * sizeof(uint64_t));
    for (size_t i = 0; i < a->cap; i++) {
        if (!a->keys[i]) continue;
        size_t j = ((size_t)a->keys[i] * 2654435761u) & (ncap - 1);
        while (nk[j]) j = (j + 1) & (ncap - 1);
        nk[j] = a->keys[i]; ns[j] = a->sc[i]; nm[j] = a->mask[i];
    }
    free(a->keys); free(a->sc); free(a->mask);
    a->keys = nk; a->sc = ns; a->mask = nm; a->cap = ncap;
}
static void acc_add(Acc *a, uint32_t gdoc, float inc, uint64_t bit) {
    if ((a->n + 1) * 10 >= a->cap * 7) {
        if (a->cap >= (1u << 24)) return;
        acc_grow(a);
    }
    uint32_t k = gdoc + 1;
    size_t i = ((size_t)k * 2654435761u) & (a->cap - 1);
    while (a->keys[i]) {
        if (a->keys[i] == k) { a->sc[i] += inc; a->mask[i] |= bit; return; }
        i = (i + 1) & (a->cap - 1);
    }
    a->keys[i] = k; a->sc[i] = inc; a->mask[i] = bit; a->n++;
}

static const char *mem_find_ci(const char *h, size_t hn, const char *nd, size_t nn);
static uint32_t bw_cutoff(int days);

/* 短语匹配：先按原样找，找不到再按"去空格"找一次。
   "多模态 对齐" 这种习惯性空格不该让结果变成 0 条。 */
static int phrase_in(const char *t, size_t tn, const QP *qp) {
    if (!t || !tn || !qp->phrase[0]) return 0;
    if (mem_find_ci(t, tn, qp->phrase, strlen(qp->phrase))) return 1;
    if (qp->phrase_ns[0] && strcmp(qp->phrase_ns, qp->phrase))
        return mem_find_ci(t, tn, qp->phrase_ns, strlen(qp->phrase_ns)) != NULL;
    return 0;
}

/* ================= helpers ================= */
static const char *mem_find_ci(const char *h, size_t hn, const char *nd, size_t nn) {
    if (!nn || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t k = 0;
        while (k < nn) {
            unsigned char a = (unsigned char)h[i + k], b = (unsigned char)nd[k];
            if (a < 0x80) a = (unsigned char)tolower(a);
            if (b < 0x80) b = (unsigned char)tolower(b);
            if (a != b) break;
            k++;
        }
        if (k == nn) return h + i;
    }
    return NULL;
}
/* 正文起点：剥掉抓取时拼进正文的标题、频道导航、竖线导航条
   probe=1 时再用"句界密度"找正文真正开头（只给没有关键词的时间线用） */
size_t body_start(const DocInfo *di, int probe) {
    static const char *NAV[] = {
        "首页","资讯","智能车","智库","活动","大会","扫码关注","登录","注册","订阅","专栏","视频",
        "直播","快报","广场","科股宝","创投","咨询","集团时光","公众号","投稿","客户端","下载",
        "设置","日夜间","主题色","收藏","RSS订阅","软媒","测评","业界","手机","电脑","搜索","推荐",
        "更多","关于","联系","广告","服务","帮助","条款","版权","合作","招聘","中文","ENGLISH",
        "风云榜","项目","社交","领域","特色","请选择","速览","今日热度","我的收藏","媒体","企服",
        "学术","论文","知识树","排行榜","标签","专题","热门","最新","评论","分享","微博","微信",
        "大字体","小字体","分享到","字号","打印","扫一扫","返回顶部","阅读全文","原文链接","展开",
        "收起","关闭","字体","无障碍","繁体","简体","默认","放大","缩小",
        "Sign In","Log In","Sign Up","Login","Register","Privacy","Terms","Cookie","Accept",
        "Blog","Docs","Menu","Command Palette","Toggle","Sidebar","Subscribe","Follow","Share",
        "Careers","Pricing","Features","Resources","Archive","Updated","Published","Read More"
    };
    const char *body = di->body;
    size_t bn = di->bodylen, b0 = 0;
    while (b0 < bn && (body[b0] == ' ' || body[b0] == '\n' || body[b0] == '\r' || body[b0] == '\t')) b0++;
    if (di->title && di->title[0] && bn - b0 > 24) {
        size_t tl = di->titlelen;
        while (tl && (di->title[tl-1] == ' ' || di->title[tl-1] == '\t' || di->title[tl-1] == '\n')) tl--;
        const char *bs = body + b0;
        size_t bl = bn - b0;
        if (tl >= 24 && tl < bl && !memcmp(bs, di->title, tl)) {
            b0 += tl;
        } else if (tl >= 24 && bl > 48 && !memcmp(bs, di->title, 6)) {
            size_t al = tl < 20 ? tl : 20;
            size_t lim = tl + 400 < bl ? tl + 400 : bl;
            const char *q = mem_find_ci(bs, lim, di->title + tl - al, al);
            if (q) b0 += (size_t)(q - bs) + al;
            else if (tl < bl) b0 += tl;
        }
        while (b0 < bn && (body[b0] == ' ' || body[b0] == '\n' || body[b0] == '\r' || body[b0] == '\t')) b0++;
    }
    for (int pass = 0; pass < 3; pass++) {
        size_t moved = b0;
        /* 频道导航段：一小段里连着出现 3 个以上导航词就整段跳过 */
        size_t lim = bn < 760 ? bn : 760, last = 0;
        int cnt = 0;
        for (size_t i = moved; i < lim; i++)
            for (size_t k = 0; k < sizeof(NAV) / sizeof(NAV[0]); k++) {
                size_t nl = strlen(NAV[k]);
                if (i + nl <= lim && !memcmp(body + i, NAV[k], nl)) { last = i + nl; cnt++; i += nl - 1; break; }
            }
        if (cnt >= 3 && last > moved && last - moved < 700) moved = last;
        /* "各地 安徽 | 北京 | 重庆…"这类竖线导航条，长度不定，反复跳 */
        for (int r = 0; r < 8; r++) {
            size_t lim2 = moved + 600 < bn ? moved + 600 : bn, bars = 0, lastbar = moved;
            for (size_t i = moved; i < lim2; i++)
                if (body[i] == '|') { bars++; lastbar = i + 1; }
            if (bars >= 4 && lastbar > moved) moved = lastbar; else break;
        }
        if (probe) {
            /* 导航是"碎词 + 空格"，正文才有句界 */
            size_t stop = moved + 900 < bn ? moved + 900 : bn;
            size_t found = 0;
            for (size_t i = moved; i + 240 < stop; i += 30) {
                int dots = 0;
                for (size_t j = i; j < i + 240; j++) {
                    const char *c = body + j;
                    if (!memcmp(c, "\u3002", 3) || !memcmp(c, "\uFF01", 3) || !memcmp(c, "\uFF1F", 3)) { dots++; j += 2; }
                    else if ((*c == '.' || *c == '!' || *c == '?') && c[1] == ' ') dots++;
                }
                if (dots >= 2) { found = i; break; }
            }
            if (found > moved) moved = found;
        }
        while (moved < bn && ((unsigned char)body[moved] & 0xC0) == 0x80) moved++;
        if (moved == b0) break;
        b0 = moved;
    }
    while (b0 < bn && ((unsigned char)body[b0] & 0xC0) == 0x80) b0++;
    return b0;
}

/* 标题高亮：先把命中的字节全部标出来，再把连续的标记合成一个 <em>。
   这样"多模"(二元组) 和 "模态" 重叠时就合成 <em>多模态</em>，不会出现半个词被切断。 */
void build_title_html(const DocInfo *di, const QueryTokens *qt, Buf *out) {
    if (!di->title || !di->titlelen) return;
    uint32_t tn = di->titlelen;
    char mask[1024];
    if (tn > sizeof(mask)) tn = sizeof(mask);
    memset(mask, 0, tn);
    for (uint32_t p = 0; p < tn; p++) {
        for (int k = 0; qt && k < qt->nt; k++) {
            size_t tl = strlen(qt->tok[k]);
            if (tl < 4) continue;                     /* 单个汉字太碎，不高亮 */
            if (p + tl > tn) continue;
            if (mem_find_ci(di->title + p, tl, qt->tok[k], tl)) memset(mask + p, 1, tl);
        }
    }
    int open = 0;
    for (uint32_t i = 0; i < tn; i++) {
        if (mask[i] && !open) { buf_str(out, "<em>"); open = 1; }
        else if (!mask[i] && open) { buf_str(out, "</em>"); open = 0; }
        unsigned char c = (unsigned char)di->title[i];
        if (c == '&') buf_str(out, "&amp;");
        else if (c == '<') buf_str(out, "&lt;");
        else if (c == '>') buf_str(out, "&gt;");
        else if (c == '"') buf_str(out, "&quot;");
        else buf_byte(out, c);
    }
    if (open) buf_str(out, "</em>");
}

void build_snippet(const DocInfo *di, const QueryTokens *qt, Buf *out) {
    if (!di->body || !di->bodylen) return;
    const char *body = di->body;
    size_t bn = di->bodylen;
    if (!qt->nt) {
        /* 时间线没有查询词：直接给正文开头 */
        size_t b0 = body_start(di, 1);
        size_t end = b0 + 200 < bn ? b0 + 200 : bn;
        while (end > b0 + 20 && end < bn && ((unsigned char)body[end] & 0xC0) == 0x80) end--;
        for (size_t i = b0; i < end; i++) {
            unsigned char c = (unsigned char)body[i];
            if (c == '\n' || c == '\r' || c == '\t') buf_byte(out, ' ');
            else if (c == '&') buf_str(out, "&amp;");
            else if (c == '<') buf_str(out, "&lt;");
            else if (c == '>') buf_str(out, "&gt;");
            else if (c >= 0x20) buf_byte(out, c);
        }
        if (end < bn) buf_str(out, "…");
        return;
    }
    size_t skip = body_start(di, 0);
    /* 正文开头常常又重复一遍标题（前面还挂着"发私信给 xxx 发送 0"之类模板），
       把标题那一段跳过去，摘要才不会从模板文字开场 */
    if (di->title && di->titlelen >= 6 && bn > skip) {
        size_t lim = bn - skip < 360 ? bn - skip : 360;
        /* 标题里通常带站点后缀（" – 量子位" / "| 雷峰网"），正文里没有，去掉再比 */
        size_t ttl = di->titlelen;
        static const char *SEP[] = { " – ", " | ", " - ", " — ", " _ ", "｜" };
        for (size_t k = 0; k < sizeof(SEP) / sizeof(SEP[0]); k++) {
            const char *sp = mem_find_ci(di->title, di->titlelen, SEP[k], strlen(SEP[k]));
            if (sp && (size_t)(sp - di->title) >= 8) {
                size_t cand = (size_t)(sp - di->title);
                if (cand < ttl) ttl = cand;
            }
        }
        const char *tp = mem_find_ci(body + skip, lim, di->title, ttl);
        if (tp) {
            size_t after = (size_t)(tp - body) + ttl;
            if (after < bn) skip = after;
        }
    }
    if (skip >= bn) skip = 0;
    /* 收集每个词的前若干次出现，挑一个"覆盖词最多"的窗口，
       而不是无脑取最早那次命中——多词查询时早期命中往往落在导航或无关段落里 */
    typedef struct { size_t pos; int tok; } Occ;
    Occ *occ = NULL;
    int nocc = 0, capocc = 0;
    /* 只在正文前 24KB 里找：摘要窗最多覆盖到那里，全文扫描纯属浪费 */
    size_t scan = bn - skip;
    if (scan > 24576) scan = 24576;
    for (int i = 0; i < qt->nt; i++) {
        size_t tl = strlen(qt->tok[i]);
        if (tl < 2) continue;
        const char *p = body + skip;
        size_t rem = scan;
        for (int k = 0; k < 12 && rem >= tl; k++) {
            const char *q2 = mem_find_ci(p, rem, qt->tok[i], tl);
            if (!q2) break;
            if (nocc == capocc) {
                capocc = capocc ? capocc * 2 : 64;
                occ = realloc(occ, (size_t)capocc * sizeof(Occ));
                if (!occ) break;
            }
            occ[nocc].pos = (size_t)(q2 - body);
            occ[nocc].tok = i;
            nocc++;
            size_t adv = (size_t)(q2 - p) + 1;
            p += adv; rem -= adv;
        }
    }
    size_t hit = skip, hitlen = 0;
    if (nocc) {
        /* 按位置插入排序（量小） */
        for (int i = 1; i < nocc; i++) {
            Occ t = occ[i];
            int j = i - 1;
            while (j >= 0 && occ[j].pos > t.pos) { occ[j + 1] = occ[j]; j--; }
            occ[j + 1] = t;
        }
        const size_t win = 240;
        int best = -1, bestc = -1;
        for (int a = 0; a < nocc; a++) {
            size_t w0 = occ[a].pos > 40 ? occ[a].pos - 40 : skip;
            int cnt = 0;
            char seen[64];
            memset(seen, 0, sizeof(seen));
            for (int b = a; b < nocc && occ[b].pos <= w0 + win; b++) {
                if (occ[b].tok < 64 && !seen[occ[b].tok]) { seen[occ[b].tok] = 1; cnt++; }
            }
            if (cnt > bestc) { bestc = cnt; best = a; }
            if (bestc == qt->nt) break;
        }
        if (best >= 0) {
            hit = occ[best].pos;
            size_t tl = strlen(qt->tok[occ[best].tok]);
            hitlen = tl;
        }
    }
    if (hit < skip) hit = skip;
    size_t start = hit > skip + 90 ? hit - 90 : skip;
    /* 尽量从句子边界开始，别把半句话当开头 */
    if (start > skip) {
        size_t lim = bn - start < 160 ? bn - start : 160;
        const char *dot = mem_find_ci(body + start, lim, "。", 3);
        if (dot) start = (size_t)(dot - body) + 3;
    }
    /* 摘要开头常常是站点自己的模板文字（作者/导语/正文/私信/扫码…），
       往前推进到下一个句号，最多推 3 次，且不能越过命中位置 */
    static const char *NAVKW[] = { "作者", "导语", "正文", "私信", "扫码", "关注", "收藏", "分享",
                                   "评论", "责编", "来源", "编辑", "发布时间", "文章预览", "摘要",
                                   "标签", "上一篇", "下一篇", "阅读全文", "责任编辑" };
    for (int round = 0; round < 3 && start < hit; round++) {
        size_t look = bn - start < 60 ? bn - start : 60;
        int bad = 0;
        for (size_t k = 0; k < sizeof(NAVKW) / sizeof(NAVKW[0]); k++)
            if (mem_find_ci(body + start, look, NAVKW[k], strlen(NAVKW[k]))) { bad = 1; break; }
        if (!bad) break;
        size_t lim = bn - start < 120 ? bn - start : 120;
        const char *dot = mem_find_ci(body + start, lim, "。", 3);
        if (!dot) break;
        size_t ns = (size_t)(dot - body) + 3;
        if (ns > hit) {
            /* 命中点之前没有可用句号，说明前面整段都是站点模板；干脆贴着命中点开场 */
            start = hit > 30 ? hit - 30 : skip;
            break;
        }
        start = ns;
    }
    if (start > skip && start < hit) {
        size_t look = bn - start < 50 ? bn - start : 50;
        for (size_t k = 0; k < sizeof(NAVKW) / sizeof(NAVKW[0]); k++)
            if (mem_find_ci(body + start, look, NAVKW[k], strlen(NAVKW[k]))) {
                start = hit > 30 ? hit - 30 : skip;
                break;
            }
    }
    free(occ);
    size_t end = hit + (hitlen ? hitlen : 0) + 150;
    if (end > bn) end = bn;
    while (start > 0 && ((unsigned char)body[start] & 0xC0) == 0x80) start--;
    while (end < bn && ((unsigned char)body[end] & 0xC0) == 0x80) end++;

    Buf plain;
    buf_init(&plain);
    for (size_t i = start; i < end; i++) {
        unsigned char c = (unsigned char)body[i];
        if (c == '\n' || c == '\r' || c == '\t') buf_byte(&plain, ' ');
        else if (c >= 0x20) buf_byte(&plain, c);
    }
    if (start > 0) buf_str(out, "…");
    size_t n = plain.len;
    char *mask = calloc(n ? n : 1, 1);
    if (mask) {
        for (size_t i = 0; i < n; i++) {
            for (int k = 0; k < qt->nt; k++) {
                size_t tl = strlen(qt->tok[k]);
                if (tl < 2 || i + tl > n) continue;
                if (mem_find_ci((const char *)plain.p + i, tl, qt->tok[k], tl)) memset(mask + i, 1, tl);
            }
        }
    }
    int open = 0;
    for (size_t i = 0; i < n; i++) {
        int on = mask ? mask[i] : 0;
        if (on && !open) { buf_str(out, "<em>"); open = 1; }
        else if (!on && open) { buf_str(out, "</em>"); open = 0; }
        unsigned char c = plain.p[i];
        if (c == '&') buf_str(out, "&amp;");
        else if (c == '<') buf_str(out, "&lt;");
        else if (c == '>') buf_str(out, "&gt;");
        else if (c == '"') buf_str(out, "&quot;");
        else buf_byte(out, c);
    }
    if (open) buf_str(out, "</em>");
    free(mask);
    if (end < bn) buf_str(out, "…");
    buf_free(&plain);
}

static int all_digits(const char *p, int n) {
    for (int i = 0; i < n; i++) if (p[i] < '0' || p[i] > '9') return 0;
    return 1;
}

/* 首页/栏目页/列表页不是文章：URL 没路径、或带列表特征段、或标题为空都算 */
static int listing_url(const char *u, uint32_t len) {
    if (!u || !len) return 1;
    char b[300];
    uint32_t n = len < sizeof(b) - 1 ? len : (uint32_t)sizeof(b) - 1;
    memcpy(b, u, n); b[n] = 0;
    const char *p = strstr(b, "://"); p = p ? p + 3 : b;
    const char *sl = strchr(p, '/');
    if (!sl || !sl[1]) return 1;
    static const char *L[] = { "/u/", "/channel", "/tag/", "/category", "/page/", "/list",
                               "/index", "/column", "/topic", "/special", "/node/", "/nav",
                               "/archive", "/search", "/home", "/banner", "homepageurl",
                               "/papers?page", "/model", "/dataset", "/newsflashes", "/live/" };
    for (size_t k = 0; k < sizeof(L) / sizeof(L[0]); k++)
        if (strstr(sl, L[k])) return 1;
    /* 末尾带斜杠的目录型 URL：/dxw/ /edu/ /gn/ 这种是频道；
       但 the-decoder 那类长 slug 文章也以 / 结尾，所以只在"段都很短"时才当频道 */
    size_t len2 = strlen(sl);
    if (len2 > 1 && sl[len2 - 1] == '/') {
        int segs = 0, maxlen = 0, cur = 0, hasnum = 0;
        for (size_t i = 1; i < len2; i++) {
            if (sl[i] == '/') {
                if (cur) { segs++; if (cur > maxlen) maxlen = cur; if (cur >= 4 && all_digits(sl + i - cur, cur)) hasnum = 1; }
                cur = 0;
            } else cur++;
        }
        if (!hasnum && segs <= 3 && maxlen <= 12) return 1;
    }
    return 0;
}

/* 候选集精排：标题命中、首段命中、查询词邻近度。
   只在进入堆的候选（通常 240~800 条）上做，不碰全部命中，
   所以一次查询多花 10~30ms，换来排序明显更"像人挑的"。 */
/* 距今天数；日期非法或未来返回 -1 */
static int days_ago(uint32_t d) {
    if (!d) return -1;
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = (int)(d / 10000) - 1900;
    tmv.tm_mon = (int)(d / 100 % 100) - 1;
    tmv.tm_mday = (int)(d % 100);
    time_t dt = timegm(&tmv);
    if (dt <= 0) return -1;
    long days = (long)((time(NULL) - dt) / 86400);
    return days < 0 ? -1 : (int)days;
}

static void refine_scores(Db *db, Hit *heap, int hn, const QueryTokens *qt) {
    if (!qt || !qt->nt || hn <= 0) return;
    char tok[8][64];
    memset(tok, 0, sizeof(tok));
    int nt = 0;
    for (int k = 0; k < qt->nt && nt < 8; k++) {
        size_t len = strlen(qt->tok[k]);
        if (len < 2) continue;
        if (len >= sizeof(tok[nt])) len = sizeof(tok[nt]) - 1;
        memcpy(tok[nt], qt->tok[k], len);
        tok[nt][len] = 0;          /* 截断路径下源 NUL 拷不到，必须显式补终止符 */
        for (size_t z = 0; z < len; z++) tok[nt][z] = (char)tolower((unsigned char)tok[nt][z]);
        nt++;
    }
    if (!nt) return;
    for (int i = 0; i < hn; i++) {
        DocInfo di;
        doc_get(&db->segs[heap[i].seg], heap[i].local, &di);
        float f = 1.0f;
        /* 标题：命中一个词加一档，全命中给到 2.0 上限 */
        if (di.title && di.titlelen) {
            char th[256];
            size_t tl = di.titlelen < sizeof(th) - 1 ? di.titlelen : sizeof(th) - 1;
            memcpy(th, di.title, tl);
            th[tl] = 0;
            for (size_t z = 0; z < tl; z++) th[z] = (char)tolower((unsigned char)th[z]);
            int hit = 0;
            for (int k = 0; k < nt; k++) if (strstr(th, tok[k])) hit++;
            if (hit) f *= 1.0f + 0.40f * (float)hit;
            if (hit == nt && nt > 1) f *= 1.08f;
            /* 标题以查询词开头（"大模型 xxx"）再抬一点 */
            if (hit && !strncmp(th, tok[0], strlen(tok[0]))) f *= 1.06f;
        }
        if (di.body && di.bodylen > 64) {
            /* 首段命中：正文前 400 字节出现查询词，通常是导语 */
            size_t head = di.bodylen < 400 ? di.bodylen : 400;
            int inhead = 0;
            for (int k = 0; k < nt; k++)
                if (mem_find_ci(di.body, head, tok[k], strlen(tok[k]))) { inhead = 1; break; }
            if (inhead) f *= 1.12f;
            /* 邻近度：多个词挤在 120 字节窗口里，八成是同一个话题在讲 */
            if (nt > 1) {
                long pos[8];
                int nf = 0;
                for (int k = 0; k < nt; k++) {
                    const char *q = mem_find_ci(di.body, di.bodylen < 4096 ? di.bodylen : 4096, tok[k], strlen(tok[k]));
                    pos[k] = q ? (long)(q - di.body) : -1;
                    if (q) nf++;
                }
                if (nf == nt) {
                    long lo = pos[0], hi = pos[0];
                    for (int k = 1; k < nt; k++) { if (pos[k] < lo) lo = pos[k]; if (pos[k] > hi) hi = pos[k]; }
                    if (hi - lo <= 120) f *= 1.28f;
                    else if (hi - lo <= 400) f *= 1.10f;
                }
            }
        }
        if (f > 2.6f) f = 2.6f;
        /* 新鲜度：两年内线性降到 0.85，最多少 15%。
           实测「大模型」前 10 条有 7 条是 2022–2023 年的旧文，而库里最新的到当月——
           搜索引擎不该把三年前的解读排在昨天的新闻前面。少 15% 足够把同分旧文压下去，
           又不至于让真正经典的解读消失。 */
        if (g_fresh) {
            int age = days_ago(di.date);
            if (age >= 0) {
                float a = age > 730 ? 1.0f : (float)age / 730.0f;
                f *= 1.0f - 0.15f * a;
            }
        }
        heap[i].score *= f;
    }
}

typedef struct { uint32_t date; int seg; uint32_t local; float score; } DHit;

static int cmp_dhit(const void *A, const void *B) {
    const DHit *a = (const DHit *)A, *b = (const DHit *)B;
    if (a->date != b->date) {
        if (!a->date) return 1;
        if (!b->date) return -1;
        return a->date > b->date ? -1 : 1;
    }
    if (a->score != b->score) return a->score > b->score ? -1 : 1;
    return 0;
}

/* 空查询 + 按时间 = 时间线：不走向量检索，直接扫全库日期，最新在前 */
/* 只给了 site: 没给关键词时，列出该站全部页面（新的在前）。
   UI 上"只看该站"按钮在没有关键词时就会走到这里，以前直接报"查询为空"。 */
static SiteIdx g_siteidx;
static int g_siteidx_on = 0;
static pthread_rwlock_t g_si_rw = PTHREAD_RWLOCK_INITIALIZER;

/* 后台重建：建表要扫全库（20 秒级），不能卡住 accept。
   建好之后整体换指针，读侧加读锁，只会看到"旧的完整"或"新的完整"。 */
static void *siteidx_rebuild_thread(void *arg) {
    Db *db = (Db *)arg;
    SiteIdx fresh;
    if (siteidx_build(&fresh, db) != 0) return NULL;
    siteidx_save(&fresh, db->root, db->ndocs);
    pthread_rwlock_wrlock(&g_si_rw);
    SiteIdx old = g_siteidx;
    g_siteidx = fresh;
    g_siteidx_on = 1;
    pthread_rwlock_unlock(&g_si_rw);
    siteidx_free(&old);
    fprintf(stderr, "站点索引已重建：%d 个 host（%llu 篇）\n",
            siteidx_hosts(&g_siteidx), (unsigned long long)db->ndocs);
    return NULL;
}

/* 启动：先读 sites.dat（几毫秒），再用后台线程重建到最新。
   重建期间用旧表，代价是可能漏掉刚抓进来的几篇。 */
void db_siteidx_init(Db *db) {
    uint64_t covered = 0;
    pthread_rwlock_wrlock(&g_si_rw);
    if (siteidx_load(&g_siteidx, db->root, &covered) == 0) g_siteidx_on = 1;
    pthread_rwlock_unlock(&g_si_rw);
    if (g_siteidx_on) fprintf(stderr, "站点索引已载入：%d 个 host（覆盖 %llu/%llu 篇）\n",
                              siteidx_hosts(&g_siteidx), (unsigned long long)covered,
                              (unsigned long long)db->ndocs);
    if (covered >= db->ndocs) return;   /* 没新文档，不用重建 */
    pthread_t t;
    if (pthread_create(&t, NULL, siteidx_rebuild_thread, db) == 0) pthread_detach(t);
    else siteidx_rebuild_thread(db);    /* 起不了线程就同步做，别把功能丢了 */
}
int db_siteidx_hosts(void) { return g_siteidx_on ? siteidx_hosts(&g_siteidx) : 0; }

/* CLI 一次性进程用：只加载与当前库完全一致的 sites.dat。
   覆盖数不够就宁可不启用（退回全库扫描保证不漏新文档），
   也不能像 serve 那样开后台线程慢慢重建、进程却已经退出。 */
int db_siteidx_load_ready(Db *db) {
    uint64_t covered = 0;
    pthread_rwlock_wrlock(&g_si_rw);
    if (siteidx_load(&g_siteidx, db->root, &covered) == 0 && covered >= db->ndocs) {
        g_siteidx_on = 1;
    } else {
        siteidx_free(&g_siteidx);
        g_siteidx_on = 0;
    }
    pthread_rwlock_unlock(&g_si_rw);
    return g_siteidx_on;
}

/* 手动重建站点索引（增量抓取后想立刻生效，或在另一台机器上预生成） */
int cmd_siteidx(const char *dbdir) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }
    SiteIdx si;
    long t0 = time(NULL);
    if (siteidx_build(&si, &db) != 0) { fprintf(stderr, "bearweb: 构建失败\n"); db_close(&db); return 1; }
    int rc = siteidx_save(&si, dbdir, db.ndocs);
    printf("站点索引：%d 个 host，%llu 篇，%ld 秒，%s\n",
           siteidx_hosts(&si), (unsigned long long)db.ndocs, (long)(time(NULL) - t0),
           rc == 0 ? "已写入 sites.dat" : "写文件失败");
    siteidx_free(&si);
    db_close(&db);
    return rc == 0 ? 0 : 1;
}

/* docid → (段, 段内号) */
static int docid_locate(Db *db, uint32_t gdoc, int *seg, uint32_t *local) {
    if (gdoc >= db->ndocs) return -1;
    int lo = 0, hi = db->nseg - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (db->segs[mid].base <= gdoc) lo = mid; else hi = mid - 1;
    }
    *seg = lo;
    *local = gdoc - db->segs[lo].base;
    return 0;
}

int db_site_timeline(Db *db, const char *site, int want, Hit **hits_out, int *nhits,
                     int *matched, double *ms) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    *hits_out = NULL; *nhits = 0; *matched = 0;
    if (!db->nseg || !site[0]) return -1;
    if (want <= 0) want = 10;
    if (want > 400) want = 400;
    uint64_t total = 0;
    for (int s = 0; s < db->nseg; s++) total += db->segs[s].ndocs;
    DHit *dh = (DHit *)xmalloc(sizeof(DHit) * (size_t)(total ? total : 1));
    int dn = 0;
    uint32_t *docs = NULL;
    int ndocs = 0;
    /* 索引可用就只信索引：索引里没有这个站 = 真的没有，
       不能因为"查到 0 条"又回退去全库扫一遍（那样 site:不存在的站 要 140ms）。 */
    int use_idx = g_siteidx_on;
    if (use_idx) {
        pthread_rwlock_rdlock(&g_si_rw);
        siteidx_collect(&g_siteidx, site, &docs, &ndocs);
        pthread_rwlock_unlock(&g_si_rw);
    }
    if (use_idx) {
        for (int k = 0; k < ndocs; k++) {
            int s; uint32_t i;
            if (docid_locate(db, docs[k], &s, &i) != 0) continue;
            DocInfo di;
            doc_get(&db->segs[s], i, &di);
            if (!di.url || !di.urllen) continue;
            if (g_date_days > 0) {
                uint32_t cut = bw_cutoff(g_date_days);
                if (!di.date || di.date < cut) continue;
            }
            if (listing_url(di.url, di.urllen)) continue;
            if (!di.titlelen) continue;
            dh[dn].date = di.date;
            dh[dn].seg = s;
            dh[dn].local = i;
            dh[dn].score = di.date ? (float)di.date : (float)(di.fetched ? di.fetched : 1);
            dn++;
        }
        free(docs);
    } else {
        for (int s = 0; s < db->nseg; s++) {
            for (uint32_t i = 0; i < db->segs[s].ndocs; i++) {
                DocInfo di;
                doc_get(&db->segs[s], i, &di);
                if (!di.url || !di.urllen) continue;
                char h[160];
                if (url_host_of_len(di.url, di.urllen, h, sizeof(h)) != 0) continue;
                int ok = site_host_match(h, site);
                if (!ok) continue;
                if (g_date_days > 0) {
                    uint32_t cut = bw_cutoff(g_date_days);
                    if (!di.date || di.date < cut) continue;
                }
                if (listing_url(di.url, di.urllen)) continue;
                if (!di.titlelen) continue;
                dh[dn].date = di.date;
                dh[dn].seg = s;
                dh[dn].local = i;
                /* 没日期的用抓取时间兜底，否则 arXiv 这类"页面无日期"的站会被排到最后 */
                dh[dn].score = di.date ? (float)di.date : (float)(di.fetched ? di.fetched : 1);
                dn++;
            }
        }
    }
    qsort(dh, (size_t)dn, sizeof(DHit), cmp_dhit);
    int outn = dn < want ? dn : want;
    Hit *hits = (Hit *)xmalloc(sizeof(Hit) * (size_t)(outn ? outn : 1));
    for (int i = 0; i < outn; i++) {
        hits[i].seg = dh[i].seg;
        hits[i].local = dh[i].local;
        hits[i].score = 0;
        hits[i].dups = 0;
    }
    free(dh);
    *hits_out = hits; *nhits = outn; *matched = dn;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    *ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    return 0;
}

int db_timeline(Db *db, int want, Hit **hits_out, int *nhits, int *matched, double *ms) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    *hits_out = NULL; *nhits = 0; *matched = 0;
    if (!db->nseg) return -1;
    if (want <= 0) want = 10;
    if (want > 400) want = 400;
    time_t now = time(NULL);
    struct tm tmv; localtime_r(&now, &tmv);
    uint32_t today = (uint32_t)((tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday);
    uint64_t total = 0;
    for (int s = 0; s < db->nseg; s++) total += db->segs[s].ndocs;
    DHit *dh = xmalloc(sizeof(DHit) * (size_t)(total ? total : 1));
    int dn = 0;
    for (int s = 0; s < db->nseg; s++) {
        for (uint32_t i = 0; i < db->segs[s].ndocs; i++) {
            DocInfo di;
            doc_get(&db->segs[s], i, &di);
            if (!di.date || di.date > today) continue;   /* 未知日期与未来日期不进时间线 */
            if (g_date_days > 0) {
                uint32_t cut = bw_cutoff(g_date_days);
                if (di.date < cut) continue;
            }
            if (!di.titlelen) continue;                   /* 没有标题的多半是列表碎片 */
            if (listing_url(di.url, di.urllen)) continue;  /* 首页/栏目/列表页不是文章 */
            dh[dn].date = di.date; dh[dn].seg = s; dh[dn].local = i; dh[dn].score = 0; dn++;
        }
    }
    qsort(dh, (size_t)dn, sizeof(DHit), cmp_dhit);
    int outn = dn < want ? dn : want;
    Hit *hits = xmalloc(sizeof(Hit) * (size_t)(outn ? outn : 1));
    for (int i = 0; i < outn; i++) { hits[i].seg = dh[i].seg; hits[i].local = dh[i].local; hits[i].score = 0; }
    free(dh);
    *hits_out = hits; *nhits = outn; *matched = dn;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    *ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    return 0;
}

/* ================= search ================= */
/* ---------------- 并行召回 ----------------
 * 一次查询要对 1060 个段逐个查词典、遍历 posting，全是只读 mmap，天然可并行。
 * 每个线程拿一段 seg 区间，各自写自己的 Acc，最后合并（按 gdoc 把分数相加、mask 相或）。
 */
typedef struct {
    uint32_t df;
    uint64_t po;
    uint32_t pl;
} PostRec;

typedef struct {
    Db *db;
    const QTok *terms;
    int nterms;
    const uint32_t *df;
    const int *active;
    const int *bitof;
    int nseg;
    uint64_t N;
    Acc *acc;
    const PostRec *recs;
    const float *idf;
} QJob;

static void *q_worker(void *arg) {
    QJob *j = (QJob *)arg;
    const float k1 = 1.2f, b = 0.75f;
    for (int s = 0; s < j->nseg; s++) {
        Seg *sg = &j->db->segs[s];
        for (int i = 0; i < j->nterms; i++) {
            if (j->terms[i].kind == 2 || !j->active[i]) continue;
            const PostRec *r = &j->recs[i * j->nseg + s];
            if (!r->pl) continue;
            int bit = j->bitof[i];
            uint64_t bitmask = 1ULL << (bit < 63 ? bit : 63);
            const uint8_t *pp = sg->post + r->po, *end = pp + r->pl;
            uint32_t prev = 0;
            while (pp < end) {
                uint32_t d = prev + (uint32_t)vint_get(&pp, end);
                prev = d;
                uint32_t tf = (uint32_t)vint_get(&pp, end);
                if ((size_t)(d + 1) * DOCREC > sg->docs_len) break;
                uint32_t dl;
                memcpy(&dl, sg->docs + (size_t)d * DOCREC, 4);
                float norm = 1.0f - b + b * (float)((double)dl / j->db->avgdl);
                float sc = j->idf[i] * ((float)tf * (k1 + 1.0f)) / ((float)tf + k1 * norm);
                acc_add(j->acc, sg->base + d, sc, bitmask);
            }
        }
    }
    return NULL;
}


/* ---- 字面查询兜底：C++ / C# / C 这类单字母+符号会被分词器拆成一个单字母词条 ----
   tokenize_query("C++") 只吐出 "c"，拿它当普通词搜就变成搜字母 c：3726 条，
   满眼 C 盘、维生素 C、USB-C，跟 C++ 无关。和离线版 litMatch 同一套规则：
   不分大小写找原串，前后不能紧挨字母或数字（C 不该命中 Claude / C++），
   标题或正文任一命中即可。 */
static int lit_in_text(const char *h, size_t hn, const char *nd, size_t nn) {
    if (!h || !hn) return 0;
    size_t from = 0;
    while (from < hn) {
        const char *q = mem_find_ci(h + from, hn - from, nd, nn);
        if (!q) return 0;
        size_t i = (size_t)(q - h);
        unsigned char pre = i > 0 ? (unsigned char)h[i - 1] : 0;
        unsigned char post = i + nn < hn ? (unsigned char)h[i + nn] : 0;
        int okpre = !( (pre >= 'a' && pre <= 'z') || (pre >= 'A' && pre <= 'Z') || (pre >= '0' && pre <= '9') );
        int okpost = !( (post >= 'a' && post <= 'z') || (post >= 'A' && post <= 'Z') || (post >= '0' && post <= '9') );
        if (okpre && okpost) return 1;
        from = i + 1;
    }
    return 0;
}
/* 在非 NUL 结尾的内存块里找 UTF-8 子串（中文词整词校验用） */
static int mem_has(const char *h, size_t hn, const char *n, size_t nn) {
    if (!h || hn < nn || !nn) return 0;
    return memmem(h, hn, n, nn) != NULL;
}

static int literal_search_run(Db *db, const char *query, int want, Hit **hits_out, int *nhits,
                              int *matched, QueryTokens *qt_out, double *ms,
                              SiteCount *facets, int maxfacets, int *nfacets, int sortby,
                              const char *site, char musts[][64], int nmusts, char nots[][64], int nnots,
                              const QTok *ctok, int nctok) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    (void)facets; (void)maxfacets;
    if (nfacets) *nfacets = 0;
    char nd[64];
    size_t nn = strlen(query);
    if (nn >= sizeof(nd)) nn = sizeof(nd) - 1;
    for (size_t i = 0; i < nn; i++) nd[i] = (char)tolower((unsigned char)query[i]);
    nd[nn] = 0;
    if (qt_out) {
        memset(qt_out, 0, sizeof(*qt_out));
        if (nn && nn < sizeof(qt_out->tok[0])) { memcpy(qt_out->tok[0], nd, nn + 1); qt_out->nt = 1; }
    }

    /* 字面兜底原本要逐篇扫描 4 万多条正文。先用倒排表里的普通/必含词拿到候选文档，
       只对候选做原始串边界核对；若这些词在索引里没有 posting，再退回全库扫描，避免漏结果。 */
    uint64_t *cand = NULL;
    size_t cand_words = 0;
    if (nn > 0 && nctok > 0) {
        cand_words = (size_t)((db->ndocs + 63) / 64);
        cand = calloc(cand_words, sizeof(uint64_t));
        size_t cand_n = 0;
        for (int s = 0; s < db->nseg; s++) {
            const Seg *sg = &db->segs[s];
            for (int i = 0; i < nctok; i++) {
                if (ctok[i].kind == 2) continue;
                uint32_t df = 0, pl = 0;
                uint64_t po = 0;
                if (!seg_find(sg, ctok[i].t, ctok[i].len, &df, &po, &pl)) continue;
                const uint8_t *pp = sg->post + po, *end = pp + pl;
                uint32_t prev = 0;
                while (pp < end) {
                    uint32_t d = prev + (uint32_t)vint_get(&pp, end);
                    prev = d;
                    (void)vint_get(&pp, end);
                    uint64_t g = (uint64_t)sg->base + d;
                    if (g >= db->ndocs) break;
                    size_t w = g / 64, b = g % 64;
                    uint64_t bit = 1ULL << b;
                    if (!(cand[w] & bit)) { cand[w] |= bit; cand_n++; }
                }
            }
        }
        if (!cand_n) { free(cand); cand = NULL; cand_words = 0; }
    }

    size_t cap = 256, n = 0;
    Hit *arr = xmalloc(cap * sizeof(Hit));
    int total = 0;
    time_t now_t = time(NULL);
    struct tm tmv;
    localtime_r(&now_t, &tmv);
    uint32_t today = (uint32_t)((tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday);
    for (int s = 0; s < db->nseg; s++) {
        const Seg *sg = &db->segs[s];
        for (uint32_t l = 0; l < sg->ndocs; l++) {
            if (cand) {
                uint64_t g = (uint64_t)sg->base + l;
                if (g >= db->ndocs || !(cand[g / 64] & (1ULL << (g % 64)))) continue;
            }
            DocInfo di;
            doc_get(sg, l, &di);
            /* --days / 网页端时间范围：和普通查询一样，缺日期算太旧 */
            if (g_date_days > 0) {
                uint32_t cut = bw_cutoff(g_date_days);
                if (!di.date || di.date < cut) continue;
            }
            /* 按时间排序：没日期、日期超前的、栏目页都不进列表（与普通查询一致） */
            if (sortby && (!di.date || di.date > today || listing_url(di.url, di.urllen))) continue;
            /* nn==0：没有正向字面串（纯 -排除 查询），所有文档都是候选，只过排除词 */
            int inT = nn ? (di.title && lit_in_text(di.title, di.titlelen, nd, nn)) : 1;
            int inB = nn ? (di.body && lit_in_text(di.body, di.bodylen, nd, nn)) : 0;
            if (!inT && !inB) continue;
            /* 站点过滤放在字面命中之后：url_host_of 对 4 万多篇全跑一遍要 5 秒，
               而真正含 C++ 的只有几百篇，只对命中的做就够了 */
            if (site && site[0]) {
                if (!di.url) continue;
                char h[160];
                if (url_host_of_len(di.url, di.urllen, h, sizeof(h)) != 0) continue;
                int ok = site_host_match(h, site);
                if (!ok) continue;
            }
            /* +必含 / -排除 修饰词对字面查询同样生效（C++ -微软 / C++ +开源） */
            int mok = 1;
            for (int mi = 0; mi < nmusts && mok; mi++) {
                size_t wl = strlen(musts[mi]);
                if (!lit_in_text(di.title, di.titlelen, musts[mi], wl) && !lit_in_text(di.body, di.bodylen, musts[mi], wl)) mok = 0;
            }
            for (int ni = 0; ni < nnots && mok; ni++) {
                size_t wl = strlen(nots[ni]);
                if (lit_in_text(di.title, di.titlelen, nots[ni], wl) || lit_in_text(di.body, di.bodylen, nots[ni], wl)) mok = 0;
            }
            if (!mok) continue;
            total++;
            if (n == cap) { cap *= 2; arr = xrealloc(arr, cap * sizeof(Hit)); }
            arr[n].seg = s; arr[n].local = l; arr[n].dups = 0;
            /* 标题原样写着 C++ 的比正文提一句的更对口；同类按日期新的在前 */
            float sc = (inT ? 60.0f : 20.0f) + (inB ? 10.0f : 0.0f);
            if (di.date) sc += (float)((di.date - 20000000) / 10000.0) * 0.01f;
            if (sortby) sc = (float)di.date;
            arr[n].score = sc;
            n++;
        }
    }
    /* 简单插入排序（命中数不大）或 qsort 按分排；同分保持原顺序 */
    for (size_t i = 1; i < n; i++) {
        Hit k = arr[i]; size_t j = i;
        while (j > 0 && arr[j - 1].score < k.score) { arr[j] = arr[j - 1]; j--; }
        arr[j] = k;
    }
    int outn = (int)(n < (size_t)want ? n : (size_t)want);
    free(cand);
    *hits_out = arr; *nhits = outn; *matched = total;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    *ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    return 0;
}


/* 全角归一：手机/中文输入法常打出 ＡＩ、全角空格、中文逗号。CLI 和 HTTP 服务
   之前直接把这串交给分词器 → ＡＩ 直接"查询为空"、大模型　开源 变成 OR 命中近万条。
   规则与离线版 normQ() 一致：中文逗号/顿号/分号→空格，全角 ASCII→半角，全角空格→空格。 */
static void normalize_query(const char *in, char *out, size_t outsz) {
    const unsigned char *p = (const unsigned char *)in;
    const unsigned char *end = p + strlen(in);
    size_t o = 0;
    while (p < end && o + 4 < outsz) {
        unsigned cp = 0; int len = 1;
        size_t rem = (size_t)(end - p);
        if (*p < 0x80) { cp = *p; }
        else if (rem >= 2 && (*p & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) { cp = ((unsigned)(*p & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
        else if (rem >= 3 && (*p & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) { cp = ((unsigned)(*p & 0x0F) << 12) | ((unsigned)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
        else if (rem >= 4 && (*p & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) { cp = ((unsigned)(*p & 0x07) << 18) | ((unsigned)(p[1] & 0x3F) << 12) | ((unsigned)(p[2] & 0x3F) << 6) | (p[3] & 0x3F); len = 4; }
        else { out[o++] = (char)*p++; continue; }
        if (cp == 0xFF0C || cp == 0x3001 || cp == 0xFF1B) cp = ' ';        /* ，、； */
        else if (cp >= 0xFF01 && cp <= 0xFF5E) cp -= 0xFEE0;               /* 全角 ASCII → 半角 */
        else if (cp == 0x3000 || cp == 0x00A0) cp = ' ';
        if (cp < 0x80) out[o++] = (char)cp;
        else if (cp < 0x800) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
        else { out[o++] = (char)(0xF0 | (cp >> 18)); out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
        p += len;
    }
    out[o] = 0;
}

int search_run(Db *db, const char *query, int want, Hit **hits_out, int *nhits,
               int *matched, QueryTokens *qt_out, double *ms, char *err, size_t errlen,
               SiteCount *facets, int maxfacets, int *nfacets, int sortby) {
    QueryTokens *qt = qt_out;
    if (nfacets) *nfacets = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    *hits_out = NULL; *nhits = 0; *matched = 0;
    if (qt) memset(qt, 0, sizeof(*qt));
    if (err && errlen) err[0] = 0;
    if (!db->nseg) { if (err && errlen) snprintf(err, errlen, "索引为空"); return -1; }
    if (want <= 0) want = 10;
    if (want > 200) want = 200;

    /* 全角归一（和离线版一致）：查询里的全角字母/空格/中文标点先转半角 */
    char nq[2048];
    normalize_query(query, nq, sizeof(nq));
    query = nq;
    QP qp;
    parse_query(query, &qp);

    /* C++、C#、单字母 C：整句被拆成只有一个单字母词条 → 走字面扫描，别拿字母 c 去搜。
       site:xxx 和它同用时（site:qbitai.com C++）也要支持：把 site: 那一段从查询里剔掉，
       剩下的当字面串传给扫描，站点过滤照常做。 */
    {
        char litq[64];
        char lmust[8][64], lnot[8][64];
        int nlm = 0, nln = 0;
        size_t lbl = 0;
        const char *pp = query;
        while (*pp) {
            while (*pp == ' ' || *pp == '\t') pp++;
            if (!*pp) break;
            const char *st = pp;
            while (*pp && *pp != ' ' && *pp != '\t') pp++;
            size_t tl3 = (size_t)(pp - st);
            if (tl3 >= 5 && !strncasecmp(st, "site:", 5)) continue;
            if (tl3 > 1 && (st[0] == '+' || st[0] == '-') && tl3 < 64) {
                if (st[0] == '+') {
                    if (nlm >= 8) continue;
                    memcpy(lmust[nlm], st + 1, tl3 - 1); lmust[nlm][tl3 - 1] = 0; nlm++;
                } else {
                    if (nln >= 8) continue;
                    memcpy(lnot[nln], st + 1, tl3 - 1); lnot[nln][tl3 - 1] = 0; nln++;
                }
                continue;
            }
            if (lbl && lbl + 1 < sizeof(litq)) litq[lbl++] = ' ';
            if (lbl + tl3 < sizeof(litq)) { memcpy(litq + lbl, st, tl3); lbl += tl3; }
        }
        /* 纯修饰查询（+C++ / -C++ / -AI）：litq 为空时，+词 就拿第一个必含词当字面串搜；
           -词 则保持空串表示"全库减去含该词的文档"。 */
        if (!lbl && nlm > 0) {
            /* 只有带符号/单字母的必含词（+C++ / +C#）才需要字面兜底；
               普通词（+AI / +开源）走常规倒排路径本来是对的，别抢过来。 */
            size_t mlen = strlen(lmust[0]);
            int sym = 0;
            for (size_t mi = 0; mi < mlen; mi++) if (lmust[0][mi] == '+' || lmust[0][mi] == '#' || lmust[0][mi] == '.') sym = 1;
            if (sym && mlen < sizeof(litq)) { memcpy(litq, lmust[0], mlen + 1); lbl = mlen; }
        }
        litq[lbl] = 0;
        int lit_ok = qp.ntk > 0 && !qp.has_phrase;
        if (!lbl && !nln) lit_ok = 0;
        size_t ql = strlen(litq);
        if (ql > 24) lit_ok = 0;
        if (lit_ok && ql && (litq[0] == '+' || litq[0] == '-')) lit_ok = 0;
        for (size_t ci = 0; lit_ok && ci < ql; ci++) {
            unsigned char ch = (unsigned char)litq[ci];
            if (ch <= 0x20 || ch >= 0x7f || ch == '"') { lit_ok = 0; break; }
        }
        for (int ti = 0; lit_ok && ti < qp.ntk; ti++) if (qp.tk[ti].kind == 0 && qp.tk[ti].len != 1) lit_ok = 0;
        if (lit_ok)
            return literal_search_run(db, litq, want, hits_out, nhits, matched, qt, ms, facets, maxfacets, nfacets, sortby, qp.site, lmust, nlm, lnot, nln, qp.tk, qp.ntk);
    }

    QTok terms[96];
    int nterms = 0;
    for (int i = 0; i < qp.ntk; i++) {
        int found = -1;
        for (int k = 0; k < nterms; k++)
            if (terms[k].len == qp.tk[i].len && !memcmp(terms[k].t, qp.tk[i].t, qp.tk[i].len)) { found = k; break; }
        if (found >= 0) {
            if (qp.tk[i].kind == 1) terms[found].kind = 1;
            if (qp.tk[i].kind == 2) terms[found].kind = 2;
        } else terms[nterms++] = qp.tk[i];
    }
    /* 多词查询里的纯中文整词（>=3 字）也要连续出现：和离线版 3.72 同一规则。
       「大模型 开源」被分词成 大模/模型/开源 三个二元组做 AND，只要页面里
       分别出现「大模」和「模型」就算过，哪怕它们隔着一百字（大规模…模型）。
       这里把「大模型」这类整词拿原文去标题/正文里核对连续出现。 */
    char phz[16][80];
    int nphz = 0;
    {
        const char *pp = query;
        while (*pp) {
            while (*pp == ' ' || *pp == '\t') pp++;
            if (!*pp) break;
            const char *st = pp;
            while (*pp && *pp != ' ' && *pp != '\t') pp++;
            size_t tl = (size_t)(pp - st);
            if (tl >= 5 && !strncasecmp(st, "site:", 5)) continue;
            if (tl && (st[0] == '+' || st[0] == '-')) { st++; tl--; }
            if (tl < 6 || tl >= 79) continue;            /* 3 个汉字 = 9 字节，这里至少 2 字宽裕判断 */
            int chars = 0, ok = 1;
            for (size_t ci = 0; ci < tl; ) {
                unsigned char c0 = (unsigned char)st[ci];
                if (c0 < 0xE0 || ci + 2 >= tl) { ok = 0; break; }
                unsigned cp = ((unsigned)(c0 & 0x0F) << 12) | ((unsigned)(st[ci+1] & 0x3F) << 6) | (unsigned)(st[ci+2] & 0x3F);
                if (cp < 0x4E00 || cp > 0x9FFF) { ok = 0; break; }
                ci += 3; chars++;
            }
            if (!ok || chars < 3) continue;
            int dup = 0;
            for (int k = 0; k < nphz; k++) if (!strcmp(phz[k], st)) { dup = 1; break; }
            if (!dup && nphz < 16) { memcpy(phz[nphz], st, tl); phz[nphz][tl] = 0; nphz++; }
        }
    }
    if (!nterms && !qp.has_phrase) {
        if (qp.site[0])
            return db_site_timeline(db, qp.site, want, hits_out, nhits, matched, ms);
        /* 空查询按时间 = 时间线；空查询按相关度没有意义 */
        if (sortby) {
            if (nfacets) *nfacets = 0;
            return db_timeline(db, want, hits_out, nhits, matched, ms);
        }
        if (err && errlen) snprintf(err, errlen, "查询为空");
        return -1;
    }

    uint64_t N = db->ndocs ? db->ndocs : 1;
    uint32_t df[96];
    PostRec *recs = xmalloc(sizeof(PostRec) * (size_t)nterms * (size_t)db->nseg);
    for (int i = 0; i < nterms; i++) {
        uint64_t d = 0;
        for (int s = 0; s < db->nseg; s++) {
            PostRec *r = &recs[i * db->nseg + s];
            r->df = 0; r->po = 0; r->pl = 0;
            if (seg_find(&db->segs[s], terms[i].t, terms[i].len, &r->df, &r->po, &r->pl))
                d += r->df;
        }
        df[i] = d > 0xffffffffULL ? 0xffffffffu : (uint32_t)d;
    }

    int active[96], bitof[96];
    int nactive = 0;
    for (int i = 0; i < nterms; i++) {
        active[i] = 1;
        bitof[i] = -1;
        if (terms[i].kind == 2) continue;
        if (terms[i].kind != 1 && N > 5000 && df[i] > N * 0.6 && nterms > 1) { active[i] = 0; continue; }
        bitof[i] = nactive++;
    }
    if (nactive == 0 && nterms > 0) {
        int best = -1;
        for (int i = 0; i < nterms; i++)
            if (terms[i].kind != 2 && (best < 0 || df[i] < df[best])) best = i;
        if (best >= 0) { active[best] = 1; bitof[best] = nactive++; }
    }

    if (qt) {
        int k = 0;
        for (int i = 0; i < nterms && k < 24; i++) {
            if (terms[i].kind == 2 || !active[i]) continue;
            size_t pl = strlen(terms[i].t);
            if (pl >= sizeof(qt->tok[k])) pl = sizeof(qt->tok[k]) - 1;
            memcpy(qt->tok[k], terms[i].t, pl);
            qt->tok[k][pl] = 0;
            k++;
        }
        qt->nt = k;
    }

    /* IDF 只预计算一次；召回按段遍历，同一文档段的 posting 尽量落在同一局部区。 */
    float idf[96];
    for (int i = 0; i < nterms; i++) {
        double id = 0.0;
        if (terms[i].kind != 2 && active[i])
            id = log(1.0 + (N - (double)df[i] + 0.5) / ((double)df[i] + 0.5));
        idf[i] = id < 0 ? 0.0f : (float)id;
    }

    /* 单线程召回。
       试过 4 线程分段召回：这个库的瓶颈是网络盘 mmap 的随机缺页（不是 CPU），
       并行不但不提速，还多出 8 份 Acc 的内存和合并开销，实测 240ms → 290ms，回退。 */
    Acc acc;
    acc_init(&acc, 1u << 18);
    QJob job;
    job.db = db;
    job.terms = terms;
    job.nterms = nterms;
    job.df = df;
    job.active = active;
    job.bitof = bitof;
    job.nseg = db->nseg;
    job.N = N;
    job.acc = &acc;
    job.recs = recs;
    job.idf = idf;
    q_worker(&job);

    /* site: 限定优先走站点索引位图：宽查询召回的候选可能有上万条，
       先按索引只保留该站文档，避免对每条候选都做 URL host 解析和随机读。 */
    uint32_t *site_docs = NULL;
    int site_ndocs = 0;
    uint64_t *sitebits = NULL;
    int site_idx_active = qp.site[0] && g_siteidx_on;
    if (site_idx_active) {
        pthread_rwlock_rdlock(&g_si_rw);
        siteidx_collect(&g_siteidx, qp.site, &site_docs, &site_ndocs);
        pthread_rwlock_unlock(&g_si_rw);
        size_t cw = (size_t)((db->ndocs + 63) / 64);
        sitebits = calloc(cw, sizeof(uint64_t));
        for (int k = 0; k < site_ndocs; k++) {
            uint64_t g = site_docs[k];
            if (g < db->ndocs) sitebits[g / 64] |= 1ULL << (g % 64);
        }
    }

    uint32_t *neg = NULL;
    size_t nneg = 0, capneg = 0;
    for (int i = 0; i < nterms; i++) {
        if (terms[i].kind != 2) continue;
        for (int s = 0; s < db->nseg; s++) {
            Seg *sg = &db->segs[s];
            const PostRec *r = &recs[i * db->nseg + s];
            if (!r->pl) continue;
            const uint8_t *pp = sg->post + r->po, *end = pp + r->pl;
            uint32_t prev = 0;
            while (pp < end) {
                uint32_t d = prev + (uint32_t)vint_get(&pp, end);
                prev = d;
                (void)vint_get(&pp, end);
                if (nneg == capneg) { capneg = capneg ? capneg * 2 : 1024; neg = xrealloc(neg, capneg * sizeof(uint32_t)); }
                neg[nneg++] = sg->base + d;
            }
        }
    }
    if (nneg) qsort(neg, nneg, sizeof(uint32_t), cmp_u32);

    /* 默认 AND：所有查询词都要出现在页面上（和主流搜索引擎一致），
       一次命中为零时自动退化为 OR，避免长查询查不到东西 */
    uint64_t allmask = 0;
    for (int i = 0; i < nterms; i++) {
        if (terms[i].kind == 2 || !active[i]) continue;
        int bit = bitof[i];
        allmask |= 1ULL << (bit < 63 ? bit : 63);
    }

    /* 短语查询（"..."）：正文命中还不够，标题命中同样算。
       但同时要把"要扫多少正文"这件事管起来——短语没法走倒排，只能逐篇 strstr；
       全库几万篇都扫一遍要 4 秒。这里按分数取前 4096 条候选，够用且在 300ms 量级。 */
    uint64_t *phset = NULL;
    size_t pcap = 0;
    if (qp.has_phrase) {
        /* 全量验证：原来候选多时只验证前 1536 条，导致「大模型」明明全库有几千篇
           却报 1501 条，跟离线版 2098 条（仅 5409 篇里）对不上。正文已 mmap 在内存，
           多扫几千篇多花不到 1 秒，换准确总数和完整候选值得。 */
        size_t need = acc.n;
        pcap = 8192;
        while (pcap < need * 2 + 16) pcap <<= 1;
        SGItem *sgv = xmalloc(sizeof(SGItem) * (acc.n ? acc.n : 1));
        size_t sn = 0;
        for (size_t i = 0; i < acc.cap; i++)
            if (acc.keys[i]) { sgv[sn].sc = acc.sc[i]; sgv[sn].g = acc.keys[i] - 1; sn++; }
        /* 大顶堆太啰嗦，直接按分数部分排序取前 need 个（sn 通常 <= 数万，qsort 够快） */
        qsort(sgv, sn, sizeof(SGItem), cmp_sg);
        size_t take = sn < need ? sn : need;
        phset = xmalloc(pcap * sizeof(uint64_t));
        memset(phset, 0, pcap * sizeof(uint64_t));
        for (size_t i = 0; i < take; i++) {
            uint64_t k = (uint64_t)sgv[i].g + 1;
            size_t j = (size_t)(k * 2654435761u) & (pcap - 1);
            while (phset[j]) j = (j + 1) & (pcap - 1);
            phset[j] = k;
        }
        free(sgv);
    }

    /* 相关度排序时多留一些候选，好做"同站最多 3 条"的多样性打散 */
    int hcap = sortby ? 20000 : (want * 4 > 240 ? want * 4 : 240);
    Hit *heap = xmalloc(sizeof(Hit) * (size_t)hcap);
    int hn = 0, matched_n = 0;
    size_t ucap = 1u << 15;
    /* 固定 32768 槽不够：全库 43897 篇的宽查询会把开放寻址表填满，插入死循环。
       至少按全库文档数 2 倍留余量。 */
    while (ucap < (size_t)db->ndocs * 2 + 16) ucap <<= 1;
    uint64_t *uset = xmalloc(ucap * sizeof(uint64_t));
    memset(uset, 0, ucap * sizeof(uint64_t));
    uint64_t *tset = xmalloc(ucap * sizeof(uint64_t));
    memset(tset, 0, ucap * sizeof(uint64_t));

    uint64_t mustmask = allmask;
    for (int attempt = 0; attempt < 2; attempt++) {
    if (attempt) {
        if (hn > 0 || matched_n > 0) break;
        mustmask = 0;
        memset(uset, 0, ucap * sizeof(uint64_t));
        memset(tset, 0, ucap * sizeof(uint64_t));
        hn = 0; matched_n = 0; *nfacets = 0;
        memset(facets, 0, sizeof(SiteCount) * (size_t)maxfacets);
    }
    for (size_t i = 0; i < acc.cap; i++) {
        if (!acc.keys[i]) continue;
        uint32_t gdoc = acc.keys[i] - 1;
        if ((acc.mask[i] & mustmask) != mustmask) continue;
        if (sitebits && !(sitebits[gdoc / 64] & (1ULL << (gdoc % 64)))) continue;
        int si = -1;
        uint32_t local = 0;
        if (docid_locate(db, gdoc, &si, &local) != 0) continue;
        DocInfo di;
        doc_get(&db->segs[si], local, &di);
        if (!di.url) continue;
        if (g_date_days > 0) {
            uint32_t cut = bw_cutoff(g_date_days);
            if (!di.date || di.date < cut) continue;   /* 没有日期的一律算太旧 */
        }
        if (!sitebits && qp.site[0]) {
            char h[160];
            if (url_host_of_len(di.url, di.urllen, h, sizeof(h)) != 0) continue;
            int ok = site_host_match(h, qp.site);
            if (!ok) continue;
        }
        if (nphz > 0) {
            int pok = 1;
            for (int pi = 0; pi < nphz; pi++) {
                size_t wl = strlen(phz[pi]);
                if (!mem_has(di.title, di.titlelen, phz[pi], wl) && !mem_has(di.body, di.bodylen, phz[pi], wl)) { pok = 0; break; }
            }
            if (!pok) continue;
        }
        if (nneg) {
            uint32_t lo = 0, hi = (uint32_t)nneg;
            int hit = 0;
            while (lo < hi) {
                uint32_t mid = (lo + hi) / 2;
                if (neg[mid] == gdoc) { hit = 1; break; }
                if (neg[mid] < gdoc) lo = mid + 1; else hi = mid;
            }
            if (hit) continue;
        }
        if (phset) {
            uint64_t k = (uint64_t)gdoc + 1;
            size_t j = (size_t)(k * 2654435761u) & (pcap - 1), hit = 0;
            while (phset[j]) { if (phset[j] == k) { hit = 1; break; } j = (j + 1) & (pcap - 1); }
            if (!hit) continue;      /* 不在前 4096 条候选里，短语就懒得为它扫正文了 */
        }
        if (qp.has_phrase) {
            int ok = phrase_in(di.title ? di.title : "", di.titlelen, &qp);
            if (!ok) ok = phrase_in(di.body ? di.body : "", di.bodylen, &qp);
            if (!ok) continue;
        }

        /* URL/标题变体去重和站点分面只处理前 hcap 候选；宽查询不扫描上万条字符串。 */
        matched_n++;
        /* 标题命中、入链权威度、列表页降权都只影响前 hcap 候选；
           宽查询有上万条时，先按倒排基础分入堆，避免给落选者算全套排序。 */
        Hit h = { si, local, acc.sc[i], 0 };
        if (hn < hcap) {
            int ci = hn;
            heap[hn++] = h;
            while (ci > 0) {
                int pa = (ci - 1) / 2;
                if (heap[pa].score <= heap[ci].score) break;
                Hit t = heap[pa]; heap[pa] = heap[ci]; heap[ci] = t;
                ci = pa;
            }
        } else if (h.score > heap[0].score) {
            heap[0] = h;
            int ci = 0;
            for (;;) {
                int l = ci * 2 + 1, r = l + 1, sm = ci;
                if (l < hn && heap[l].score < heap[sm].score) sm = l;
                if (r < hn && heap[r].score < heap[sm].score) sm = r;
                if (sm == ci) break;
                Hit t = heap[sm]; heap[sm] = heap[ci]; heap[ci] = t;
                ci = sm;
            }
        }
    }
    }
    /* 前 hcap 候选再补算标题命中、入链权威度和列表页降权。 */
    if (!sortby) {
        for (int j = 0; j < hn; j++) {
            DocInfo di;
            doc_get(&db->segs[heap[j].seg], heap[j].local, &di);
            float score = heap[j].score;
            char lowtitle[256];
            size_t tn = di.titlelen < sizeof(lowtitle) - 1 ? di.titlelen : sizeof(lowtitle) - 1;
            for (size_t k = 0; k < tn; k++) lowtitle[k] = (char)tolower((unsigned char)di.title[k]);
            lowtitle[tn] = 0;
            int all = qt && qt->nt > 0;
            for (int k = 0; qt && k < qt->nt; k++) {
                if (strlen(qt->tok[k]) > 1 && !strstr(lowtitle, qt->tok[k])) { all = 0; break; }
            }
            if (all) score *= 1.6f;
            if (qt && qt->nt == 1 && strstr(lowtitle, qt->tok[0])) score *= 1.3f;
            if (di.url) {
                char ub[1024];
                size_t ul = di.urllen < sizeof(ub) - 1 ? di.urllen : sizeof(ub) - 1;
                memcpy(ub, di.url, ul);
                ub[ul] = 0;
                if (strstr(ub, "/tag/") || strstr(ub, "/tags/") ||
                    strstr(ub, "/category/") || strstr(ub, "/categor") ||
                    strstr(ub, "/page/") || strstr(ub, "/author/") ||
                    strstr(ub, "/topic/") || strstr(ub, "/channel/") ||
                    strstr(ub, "/list") || strstr(ub, ".html?page="))
                    score *= 0.55f;
            }
            const AnchorEnt *ae = anchor_find(&db->anchors, hash64(di.url, di.urllen));
            if (ae) {
                double boost = 1.0 + 0.11 * log2((double)ae->indeg + 1.0);
                if (boost > 1.55) boost = 1.55;
                score *= (float)boost;
                if (ae->text) {
                    int am = 0;
                    for (int k = 0; qt && k < qt->nt; k++) {
                        if (strlen(qt->tok[k]) > 1 && strstr(ae->text, qt->tok[k])) am++;
                    }
                    if (am) score *= 1.10f + 0.04f * (float)am;
                }
            }
            heap[j].score = score;
        }
    }

    /* 前 hcap 候选再做 URL/标题变体去重和站点分面，避免上万条候选逐条解析字符串。 */
    if (!sortby) {
        memset(uset, 0, ucap * sizeof(uint64_t));
        memset(tset, 0, ucap * sizeof(uint64_t));
        if (facets && maxfacets > 0) { memset(facets, 0, sizeof(SiteCount) * (size_t)maxfacets); *nfacets = 0; }
        int dw = 0;
        for (int j = 0; j < hn; j++) {
            DocInfo di;
            doc_get(&db->segs[heap[j].seg], heap[j].local, &di);
            if (!di.url || !di.urllen) continue;
            char ubuf[600];
            size_t uul = di.urllen < sizeof(ubuf) - 1 ? di.urllen : sizeof(ubuf) - 1;
            memcpy(ubuf, di.url, uul);
            ubuf[uul] = 0;
            const char *k = ubuf;
            if (!strncmp(k, "https://", 8)) k += 8;
            else if (!strncmp(k, "http://", 7)) k += 7;
            if (!strncmp(k, "www.", 4)) k += 4;
            char kbuf[600];
            size_t kl = strlen(k);
            if (kl >= sizeof(kbuf)) kl = sizeof(kbuf) - 1;
            memcpy(kbuf, k, kl);
            kbuf[kl] = 0;
            for (size_t z = 0; z < kl; z++) kbuf[z] = (char)tolower((unsigned char)kbuf[z]);
            while (kl > 1 && kbuf[kl-1] == '/') kbuf[--kl] = 0;
            uint64_t uh = hash64(kbuf, kl);
            if (!uh) uh = 1;
            size_t ui = (size_t)(uh & (ucap - 1));
            int dup = 0;
            while (uset[ui]) { if (uset[ui] == uh) { dup = 1; break; } ui = (ui + 1) & (ucap - 1); }
            if (dup) continue;
            uset[ui] = uh;
            size_t tl2 = di.title ? di.titlelen : 0;
            if (tl2 >= 15) {
                size_t tcut = tl2 < 21 ? tl2 : 21;
                uint64_t th = hash64(di.title, tcut);
                if (!th) th = 1;
                size_t ti2 = (size_t)(th & (ucap - 1));
                while (tset[ti2]) { if (tset[ti2] == th) { dup = 1; break; } ti2 = (ti2 + 1) & (ucap - 1); }
                if (dup) continue;
                tset[ti2] = th;
            }
            if (facets && maxfacets > 0) {
                char hh[128];
                if (url_host_of_len(di.url, di.urllen, hh, sizeof(hh)) == 0) {
                    int found = -1;
                    for (int f = 0; f < *nfacets; f++) if (!strcmp(facets[f].host, hh)) { found = f; break; }
                    if (found >= 0) facets[found].n++;
                    else if (*nfacets < maxfacets) { snprintf(facets[*nfacets].host, 128, "%s", hh); facets[*nfacets].n = 1; (*nfacets)++; }
                }
            }
            heap[dw++] = heap[j];
        }
        hn = dw;
    }
    /* 只精排前 160 条：更靠后的结果翻十页也看不到，没必要为它们读正文 */
    if (!sortby) refine_scores(db, heap, hn < 160 ? hn : 160, qt);
    qsort(heap, (size_t)hn, sizeof(Hit), cmp_hit);

    /* 正文指纹 + 标题前缀去重：只对排在前面的结果做（200 条以内的正文哈希很便宜，
       但对全部候选做就等于把每个页面的正文都读一遍） */
    if (hn > 1) {
        /* 时间排序时 hcap=20000，4096 槽的固定去重表在结果超过 4096 篇时
           会被填满，哈希探查 while 死循环（`bearweb search -t 大模型` 直接卡死）。
           按实际命中数动态扩容。 */
        size_t dcap = 4096, dcap2 = 4096;
        while (dcap < (size_t)hn * 2 + 16) dcap <<= 1;
        dcap2 = dcap;
        uint64_t *cset2 = calloc(dcap, sizeof(uint64_t));
        uint64_t *tset2 = calloc(dcap2, sizeof(uint64_t));
        if (cset2 && tset2) {
            int w = 0;
            for (int i = 0; i < hn; i++) {
                DocInfo di;
                doc_get(&db->segs[heap[i].seg], heap[i].local, &di);
                int dupe = 0;
                size_t pl = di.bodylen < 300 ? di.bodylen : 300;
                uint64_t ch = hash64(di.body ? di.body : "", pl);
                ch ^= hash64(di.title ? di.title : "", di.titlelen) * 1099511628211ULL;
                if (!ch) ch = 1;
                size_t ci = (size_t)(ch & (dcap - 1));
                while (cset2[ci]) { if (cset2[ci] == ch) { dupe = 1; break; } ci = (ci + 1) & (dcap - 1); }
                if (!dupe) {
                    size_t tl = di.title ? di.titlelen : 0;
                    if (tl >= 15) {
                        size_t cut = tl < 21 ? tl : 21;
                        uint64_t th = hash64(di.title, cut);
                        if (!th) th = 1;
                        size_t ti = (size_t)(th & (dcap2 - 1));
                        while (tset2[ti]) { if (tset2[ti] == th) { dupe = 1; break; } ti = (ti + 1) & (dcap2 - 1); }
                        if (!dupe) tset2[ti] = th;
                    }
                    if (!dupe) cset2[ci] = ch;
                }
                if (!dupe) heap[w++] = heap[i];
            }
            hn = w;
        }
        free(cset2);
        free(tset2);
    }

    if (!sortby && hn > want) {
        /* 同站限流：一家站最多占前 3 位，避免整页都是量子位。
           先按相关度取，限流后不够数再放宽补齐。 */
        Hit *out = xmalloc(sizeof(Hit) * (size_t)want);
        char hosts[32][128];
        int cnt[32], nh = 0, nout = 0;
        for (int i = 0; i < hn && nout < want; i++) {
            DocInfo di;
            doc_get(&db->segs[heap[i].seg], heap[i].local, &di);
            char h[128] = "";
            if (di.url && url_host_of_len(di.url, di.urllen, h, sizeof(h)) == 0) {
                if (!strncmp(h, "www.", 4)) memmove(h, h + 4, strlen(h + 4) + 1);
            }
            int slot = -1;
            for (int z = 0; z < nh; z++) if (!strcmp(hosts[z], h)) { slot = z; break; }
            if (slot < 0 && nh < 32) { slot = nh++; snprintf(hosts[slot], sizeof(hosts[slot]), "%s", h); cnt[slot] = 0; }
            if (slot >= 0 && cnt[slot] >= 3) continue;
            if (slot >= 0) cnt[slot]++;
            out[nout++] = heap[i];
        }
        if (nout < want) {   /* 限流后不够，按原顺序补满 */
            for (int i = 0; i < hn && nout < want; i++) {
                int dup = 0;
                for (int z = 0; z < nout; z++)
                    if (out[z].seg == heap[i].seg && out[z].local == heap[i].local) { dup = 1; break; }
                if (!dup) out[nout++] = heap[i];
            }
        }
        memcpy(heap, out, sizeof(Hit) * (size_t)nout);
        free(out);
        hn = nout;
    }

    if (sortby) {
        /* 按发布时间倒序重排；没有日期的排在最后，同日期按相关度 */
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        uint32_t today = (uint32_t)((tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday);
        DHit *dh = xmalloc(sizeof(DHit) * (size_t)(hn ? hn : 1));
        int dn = 0;
        for (int i = 0; i < hn; i++) {
            DocInfo di;
            doc_get(&db->segs[heap[i].seg], heap[i].local, &di);
            /* 没有日期、或日期比今天还晚（多半是首页上的日历/预告控件）都不参与时间排序 */
            if (!di.date || di.date > today) continue;
            /* 首页/栏目/列表页不是文章，时间排序里排除掉 */
            if (listing_url(di.url, di.urllen)) continue;
            dh[dn].date = di.date; dh[dn].seg = heap[i].seg;
            dh[dn].local = heap[i].local; dh[dn].score = heap[i].score; dn++;
        }
        qsort(dh, (size_t)dn, sizeof(DHit), cmp_dhit);
        int outn = dn < want ? dn : want;
        for (int i = 0; i < outn; i++) {
            heap[i].seg = dh[i].seg; heap[i].local = dh[i].local; heap[i].score = dh[i].score;
        }
        hn = outn;
        free(dh);
    }

    /* 列表页/标签页/栏目页沉底（稳定分区，不打乱前面的相对次序）：
       它们标题里往往就是关键词本身（"苹果-量子位"、"IT之家 苹果"），不沉底必霸榜 */
    if (hn > 1) {
        Hit *tmp = xmalloc(sizeof(Hit) * (size_t)hn);
        int a = 0, b = hn;
        for (int i = hn - 1; i >= 0; i--) {
            DocInfo di;
            doc_get(&db->segs[heap[i].seg], heap[i].local, &di);
            if (listing_url(di.url, di.urllen)) tmp[--b] = heap[i];
            else tmp[a++] = heap[i];
        }
        /* 前半段是文章，倒序写入过，这里整体翻转回原顺序 */
        for (int i = 0, j = a - 1; i < j; i++, j--) { Hit t = tmp[i]; tmp[i] = tmp[j]; tmp[j] = t; }
        memcpy(heap, tmp, sizeof(Hit) * (size_t)hn);
        free(tmp);
    }

    *hits_out = heap;
    *nhits = hn;
    *matched = matched_n;
    free(neg);
    free(site_docs);
    free(sitebits);
    free(phset);
    free(uset);
    free(tset);
    free(recs);
    free(acc.keys); free(acc.sc); free(acc.mask);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    *ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    return 0;
}


int g_sortby = 0;
__thread int g_fresh = 1;   /* 1=对旧内容轻微降权（默认），0=纯相关度 */
__thread int g_date_days = 0;

/* 今天往回推 days 天，返回 YYYYMMDD（和 DocInfo.date 同格式，直接比大小即可） */
static uint32_t bw_cutoff(int days) {
    /* 0 表示不限制；CLI 曾允许 --days 1000000，日期会回到很久以前甚至
       localtime_r 失败，cut 变成垃圾值。上限对齐 HTTP 的 3650 天（10 年）。 */
    if (days <= 0) return 0;
    if (days > 3650) days = 3650;
    time_t now = time(NULL);
    time_t t = now - (time_t)days * 86400;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return 0;
    return (uint32_t)((tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday);
}

int db_suggest(Db *db, const char *q, char out[][128], int maxn) {
    if (!db->titles || !q[0]) return 0;
    size_t ql = strlen(q);
    int n = 0;
    for (size_t i = 0; i < db->ntitles && n < maxn; i++) {
        const char *t = db->titles[i];
        uint32_t tl = db->titlelens[i];
        if (tl < ql) continue;
        if (!mem_find_ci(t, tl, q, ql)) continue;
        uint32_t cut = tl < 100 ? tl : 100;
        while (cut && ((unsigned char)t[cut - 1] & 0xC0) == 0xC0) cut--;
        int dup = 0;
        for (int k = 0; k < n; k++) if (!strncmp(out[k], t, cut) && !out[k][cut]) { dup = 1; break; }
        if (dup) continue;
        memcpy(out[n], t, cut);
        out[n][cut] = 0;
        /* 标题里的站点后缀（|xxx）截掉，建议更像"搜索词" */
        char *bar = strchr(out[n], '|');
        if (bar && (size_t)(bar - out[n]) >= 9) { *bar = 0; }
        size_t ol = strlen(out[n]);
        while (ol && (out[n][ol-1] == ' ' || out[n][ol-1] == '_')) out[n][--ol] = 0;
        utf8_clean(out[n]);
        if (out[n][0]) {
            if (tl > cut) strncat(out[n], "…", sizeof(out[n]) - strlen(out[n]) - 1);
            n++;
        }
    }
    return n;
}

/* 打印一次检索的结果（供 CLI 与交互模式共用） */
static void print_result(Db *db, const char *query, int n, int page, int sortby) {
    int want = n * (page > 0 ? page : 1);
    Hit *hits = NULL;
    int nh = 0, matched = 0;
    double ms = 0;
    QueryTokens qt;
    char err[256];
    SiteCount facets[12];
    int nf = 0;
    memset(facets, 0, sizeof(facets));
    if (search_run(db, query, want, &hits, &nh, &matched, &qt, &ms, err, sizeof(err),
                   facets, 12, &nf, sortby) != 0) {
        fprintf(stderr, "bearweb: %s\n", err);
        return;
    }
    if (query[0])
        printf("「%s」 约 %d 条结果，用时 %.0f ms（索引 %llu 个网页）\n\n", query, matched, ms,
               (unsigned long long)db->ndocs);
    else
        printf("最新收录 · 有日期的文章 %d 篇，用时 %.0f ms（索引 %llu 个网页）\n\n", matched, ms,
               (unsigned long long)db->ndocs);
    int start = (page > 1 ? page - 1 : 0) * n;
    Buf sn;
    buf_init(&sn);
    for (int i = start; i < nh && i < start + n; i++) {
        DocInfo di;
        doc_get(&db->segs[hits[i].seg], hits[i].local, &di);
        printf("%d. %.*s\n   %.*s\n", i + 1, (int)di.titlelen, di.title, (int)di.urllen, di.url);
        sn.len = 0;
        build_snippet(&di, &qt, &sn);
        if (sn.len) printf("   %.*s\n", (int)sn.len, sn.p);
        printf("\n");
    }
    buf_free(&sn);
    free(hits);
}

/* 交互式检索：索引只载入一次，之后每次查询都省掉冷启动。
   每一行都重置日期/新鲜度等全局状态；行内也支持 -t/--time、--days N/-d N，
   避免上次命令留下的 --days 把下一次普通查询悄悄过滤掉。 */
static int shell_days_parse(const char *s) {
    if (!s || !*s) return -1;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s) return -1;
    if (v < 0) v = 0;
    if (v > 3650) v = 3650;
    return (int)v;
}

int cmd_shell(const char *dbdir) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 打不开索引 %s\n", dbdir); return 1; }
    db_open_extras(&db);
    db_siteidx_load_ready(&db);
    uint64_t terms = 0;
    for (int i = 0; i < db.nseg; i++) terms += db.segs[i].nterms;
    printf("BearWeb %s 交互检索 | 索引 %llu 页 / %llu 词条 / %d 段\n",
           BW_VERSION, (unsigned long long)db.ndocs, (unsigned long long)terms, db.nseg);
    printf("直接输入关键词回车即可；:time 切时间排序  :rel 切相关度  :stats 规模  :quit 退出\n");
    printf("行内可用: -t|--time 按时间；--days N|-d N 只看最近 N 天\n\n");
    int sortby = 0;
    char line[1024];
    while (1) {
        g_sortby = 0;
        g_date_days = 0;
        g_fresh = 1;
        printf("bearweb> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        size_t ln = strlen(line);
        while (ln && (line[ln-1] == '\n' || line[ln-1] == '\r' || line[ln-1] == ' ')) line[--ln] = 0;
        if (!ln) continue;
        if (!strcmp(line, ":quit") || !strcmp(line, ":q") || !strcmp(line, "exit")) break;
        if (!strcmp(line, ":time")) { sortby = 1; printf("排序：按时间\n\n"); continue; }
        if (!strcmp(line, ":tl")) { print_result(&db, "", 10, 1, 1); continue; }
        if (!strcmp(line, ":rel")) { sortby = 0; printf("排序：按相关度\n\n"); continue; }
        if (!strcmp(line, ":stats")) {
            printf("索引 %llu 页 / %llu 词条 / %d 段 / %d 站点\n\n",
                   (unsigned long long)db.ndocs, (unsigned long long)terms, db.nseg, db.nhosts);
            continue;
        }
        if (!strcmp(line, ":help") || !strcmp(line, "?")) {
            printf(":time 按时间  :rel 按相关度  :stats 规模  :quit 退出\n");
            printf("行内参数: -t|--time；--days N|-d N\n");
            printf("查询语法: +必须 -排除 「短语」 site:example.com\n\n");
            continue;
        }
        char qline[sizeof(line)];
        qline[0] = 0;
        size_t ql = 0;
        char *save = NULL;
        for (char *tok = strtok_r(line, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
            if (!strcmp(tok, "-t") || !strcmp(tok, "--time")) { sortby = 1; continue; }
            if (!strcmp(tok, "--days") || !strcmp(tok, "-d")) {
                char *next = strtok_r(NULL, " \t", &save);
                int d = shell_days_parse(next);
                if (d < 0) { fprintf(stderr, "--days 不是合法数字: %s\n", next ? next : "（缺值）"); continue; }
                g_date_days = d;
                continue;
            }
            if (ql && ql < sizeof(qline) - 1) qline[ql++] = ' ';
            size_t tl = strlen(tok);
            if (ql + tl < sizeof(qline) - 1) {
                memcpy(qline + ql, tok, tl);
                ql += tl;
            }
        }
        qline[ql] = 0;
        if (!qline[0]) continue;
        print_result(&db, qline, 10, 1, sortby);
    }
    db_close(&db);
    return 0;
}

int cmd_search(const char *dbdir, const char *query, int n, int page) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 打不开索引 %s\n", dbdir); return 1; }
    db_siteidx_load_ready(&db);
    print_result(&db, query, n, page, g_sortby);
    db_close(&db);
    return 0;
}


int cmd_stats(const char *dbdir) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }
    uint64_t terms = 0;
    for (int i = 0; i < db.nseg; i++) terms += db.segs[i].nterms;
    printf("索引库  : %s\n段      : %d\n网页数  : %llu\n词条数  : %llu\n平均长度: %.1f\n",
           dbdir, db.nseg, (unsigned long long)db.ndocs, (unsigned long long)terms, db.avgdl);
    char p[1300];
    snprintf(p, sizeof(p), "%s/INFO", dbdir);
    /* INFO 只是上一次抓取留下的备注：pages/this_run 指那一轮入库数，不是全库总量，
       全库总量看上面的统计。加行前缀免得被误读。 */
    FILE *f = fopen(p, "r");
    if (f) {
        char line[512];
        int first = 1;
        while (fgets(line, sizeof(line), f)) {
            if (first) { printf("上次抓取: "); first = 0; }
            fputs(line, stdout);
        }
        fclose(f);
    }
    db_close(&db);
    return 0;
}

/* ================= 相关搜索 ================= */
/* 思路：取前若干条命中的标题，统计与查询词无关、但在这些标题里反复出现的中文词，
   用"原查询 + 该词"拼成相关搜索。纯本地统计，不依赖任何外部接口。 */
typedef struct { char t[64]; int n; int tn; } RelTerm;

/* 相关搜索：统计命中标题里"与查询词无关、但反复出现"的汉语二元词。
   标题先砍掉最后的栏目标签（_新浪财经_新浪网 之类），再统计；
   选词时跳过与原词重叠的候选，避免「政策 中央 / 政策 央经」这种重复。 */
typedef struct { const char *base; RelTerm *tab; int *nt; int cap; int w; } RelCtx;

/* 全库文档频率：出现在几乎所有页面上的词多半是导航/栏目，不该当相关词 */
static uint32_t term_df_total(Db *db, const char *t) {
    uint16_t len = (uint16_t)strlen(t);
    uint32_t df = 0, plen;
    uint64_t poff;
    for (int i = 0; i < db->nseg; i++) {
        uint32_t d = 0;
        if (seg_find(&db->segs[i], t, len, &d, &poff, &plen)) df += d;
    }
    return df;
}

/* 站名/栏目名，不当作相关词 */
static const char *REL_BLACK[] = {
    "人民网","新华网","中新网","中国网","央视网","光明网","新浪","搜狐","网易","腾讯",
    "凤凰","环球","财经","东方","央视","新华","中新","记者","报道","编辑","来源",
    "责任","责编","原文","链接","首页","专题","频道","客户端","微信","微博","视频",
    "如何","什么","哪些","怎么","怎样","为何","是否","可以","我们","他们","你们",
    "这个","那个","每年","每月","每日","今年","今日","最新","大全","图片","消息","全文",
    "看待","成为","表示","认为","目前","已经","正在","需要","以及","还有","同时",
    "登录","注册","订阅","专栏","游戏","健康","邮箱","导航","退出","设置","中心","平台",
    "园子","闪存","搜索","推荐","更多","关于","联系","广告","服务","帮助","条款","版权",
    "合作","招聘","手机版","客户端","下载","安装","产品","功能","用户","内容","点击","查看",
    "新浪网","新闻网","中国政府","人民日报","新华社","环球网","金融界","东方财富","同花顺",
    "澎湃","界面","凤凰网","网易","搜狐网","腾讯网","央视网","中国青年","经济日报"
};

static void rel_tok(void *vp, const char *term, uint32_t len) {
    RelCtx *c = (RelCtx *)vp;
    if (len < 6 || len > 12) return;
    for (size_t b = 0; b < sizeof(REL_BLACK) / sizeof(REL_BLACK[0]); b++) {
        size_t bl = strlen(REL_BLACK[b]);
        if (bl != len) continue;
        if (!memcmp(term, REL_BLACK[b], len)) return;
    }
    /* 词本身是查询词的一部分就跳过（定长比较，不依赖 NUL 结尾） */
    {
        size_t bl = strlen(c->base);
        for (size_t i = 0; i + len <= bl; i++)
            if (!memcmp(c->base + i, term, len)) return;
    }
    for (int z = 0; z < *c->nt; z++)
        if ((uint32_t)strlen(c->tab[z].t) == len && !memcmp(c->tab[z].t, term, len)) {
            c->tab[z].n += c->w;
            if (c->w > 1) c->tab[z].tn++;
            return;
        }
    if (*c->nt < c->cap) {
        memcpy(c->tab[*c->nt].t, term, len);
        c->tab[*c->nt].t[len] = 0;
        c->tab[*c->nt].n = c->w;
        c->tab[*c->nt].tn = (c->w > 1);
        (*c->nt)++;
    }
}

int db_related(Db *db, const char *q, const Hit *hits, int nhits, char out[][96], int maxn) {
    if (!db->nseg || !q[0] || maxn <= 0) return 0;
    char base[128];
    snprintf(base, sizeof(base), "%s", q);
    char *sp = strstr(base, "site:");
    if (sp) {
        char *e = strchr(sp, ' ');
        if (e) memmove(sp, e + 1, strlen(e + 1) + 1);
        else *sp = 0;
        while (base[0] == ' ') memmove(base, base + 1, strlen(base));
    }
    if (strlen(base) < 6) return 0;

    RelTerm tab[320];
    int nt = 0, ndocs = 0;
    /* 只看查询词附近 ±30 字节的上下文：相关搜索要的是"跟它一起出现的词"，
       整页词频会被导航、频道列表污染 */
    size_t bl = strlen(base);
    for (int i = 0; i < nhits && i < 60; i++) {
        DocInfo di;
        doc_get(&db->segs[hits[i].seg], hits[i].local, &di);
        if (!di.body || di.bodylen < 32) continue;
        /* 标题里的词算"强证据" */
        if (di.title && di.titlelen) {
            char th[220];
            uint32_t tc = di.titlelen < 200 ? di.titlelen : 200;
            /* 200 字节的截断点常常落在汉字中间，回退到字符边界 */
            while (tc > 0 && ((unsigned char)di.title[tc] & 0xC0) == 0x80) tc--;
            memcpy(th, di.title, tc);
            th[tc] = 0;
            /* 剥掉标题尾巴的栏目标签，别把"新浪/新华网"学成相关词 */
            for (int pass = 0; pass < 3; pass++) {
                int cut = -1;
                for (uint32_t k = tc; k > 24; k--) {
                    unsigned char c0 = (unsigned char)th[k - 1];
                    if (c0 == '|' || c0 == '_' || c0 == '-') { cut = (int)(k - 1); break; }
                }
                if (cut < 0 || (int)tc - cut > 24) break;
                tc = (uint32_t)cut;
                th[tc] = 0;
            }
            RelCtx rt = { base, tab, &nt, 320, 2 };
            lex_segment(th, tc, rel_tok, &rt, NULL);
        }
        uint32_t cap = di.bodylen < 12000 ? di.bodylen : 12000;
        int nocc = 0;
        for (uint32_t k = 0; k + bl <= cap && nocc < 4; k++) {
            if (memcmp(di.body + k, base, bl)) continue;
            nocc++;
            uint32_t s0 = k > 30 ? k - 30 : 0;
            uint32_t e0 = k + (uint32_t)bl + 36;
            if (e0 > cap) e0 = cap;
            /* 对齐到 UTF-8 字符边界，避免切出半个字 */
            while (s0 < e0 && ((unsigned char)di.body[s0] & 0xC0) == 0x80) s0++;
            char win[128];
            uint32_t wl = e0 - s0;
            if (wl > sizeof(win) - 1) wl = sizeof(win) - 1;
            memcpy(win, di.body + s0, wl);
            win[wl] = 0;
            RelCtx rcl = { base, tab, &nt, 320, 1 };
            lex_segment(win, wl, rel_tok, &rcl, NULL);
            k += (uint32_t)bl;
        }
        ndocs++;
    }
    if (ndocs < 3) return 0;

    /* term_df_total 要在 1000+ 个分段里各查一次词典，是这里最贵的操作：
       先按出现次数挑出前 16 个候选，只对它们查 df，避免 300 多个词全查一遍 */
    int cand[16], ncand = 0;
    for (int z = 0; z < nt; z++) {
        if (tab[z].n < 3 || tab[z].tn < 1) continue;
        if (tab[z].n * 10 > ndocs * 6) continue;   /* 大半页面都有，多半是栏目标签 */
        int put;
        if (ncand < 16) {
            put = ncand;
            ncand++;
        } else {
            if (tab[z].n <= tab[cand[ncand - 1]].n) continue;
            put = 15;
        }
        while (put > 0 && tab[cand[put - 1]].n < tab[z].n) { cand[put] = cand[put - 1]; put--; }
        cand[put] = z;
    }
    int n = 0;
    while (n < maxn) {
        int best = -1;
        for (int z = 0; z < ncand; z++) {
            int t = cand[z];
            if (tab[t].n < 3) continue;
            /* 全库太常见的词（导航、频道名）也不是"相关词" */
            if (term_df_total(db, tab[t].t) > (uint32_t)tab[t].n * 25) { tab[t].n = -1; continue; }
            if (best < 0 || tab[t].n > tab[best].n) best = t;
        }
        if (best < 0) break;
        /* 与已选词有包含关系就跳过 */
        int clash = 0;
        for (int i = 0; i < n; i++) {
            const char *a = out[i] + strlen(base);
            if (strstr(a, tab[best].t) || strstr(tab[best].t, a)) { clash = 1; break; }
        }
        tab[best].n = -1;
        if (clash) continue;
        size_t blen = strlen(base), tl = strlen(tab[best].t);
        if (blen + tl >= sizeof(out[n])) continue;
        memcpy(out[n], base, blen);
        memcpy(out[n] + blen, tab[best].t, tl);
        out[n][blen + tl] = 0;
        n++;
    }
    return n;
}
