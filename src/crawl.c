#include "net.h"

/* ================= arena ================= */
typedef struct ABlk { struct ABlk *next; size_t used, cap; char data[1]; } ABlk;
typedef struct { ABlk *head; } Arena;

int g_refetch = 0;
int g_no_resume = 0;
int g_force = 0;

static void *arena_alloc(Arena *a, size_t n) {
    n = (n + 7) & ~(size_t)7;
    if (!a->head || a->head->used + n > a->head->cap) {
        size_t cap = n > (1u << 20) ? n : (1u << 20);
        ABlk *b = xmalloc(sizeof(ABlk) + cap);
        b->next = a->head; b->used = 0; b->cap = cap;
        a->head = b;
    }
    void *p = a->head->data + a->head->used;
    a->head->used += n;
    return p;
}
static void arena_free(Arena *a) {
    ABlk *b = a->head;
    while (b) { ABlk *n = b->next; free(b); b = n; }
    a->head = NULL;
}

/* ================= term map ================= */
typedef struct {
    char *term;
    uint16_t tlen;
    uint64_t hash;
    uint32_t n, cap;
    uint32_t *docs, *tfs;
} TEnt;

typedef struct {
    TEnt **slot;
    size_t cap, used, nent;
    uint64_t posts;
    Arena ar;
} Map;

static void map_init(Map *m) {
    m->cap = 1u << 14;
    m->slot = xmalloc(m->cap * sizeof(TEnt *));
    memset(m->slot, 0, m->cap * sizeof(TEnt *));
    m->used = m->nent = 0;
    m->posts = 0;
    m->ar.head = NULL;
}
static void map_rehash(Map *m) {
    size_t ncap = m->cap * 2;
    TEnt **ns = xmalloc(ncap * sizeof(TEnt *));
    memset(ns, 0, ncap * sizeof(TEnt *));
    for (size_t i = 0; i < m->cap; i++) {
        TEnt *e = m->slot[i];
        if (!e) continue;
        size_t j = (size_t)(e->hash & (ncap - 1));
        while (ns[j]) j = (j + 1) & (ncap - 1);
        ns[j] = e;
    }
    free(m->slot);
    m->slot = ns;
    m->cap = ncap;
}
static TEnt *map_get(Map *m, const char *term, uint16_t len, uint64_t h) {
    if ((m->used + 1) * 10 >= m->cap * 7) map_rehash(m);
    size_t i = (size_t)(h & (m->cap - 1));
    while (m->slot[i]) {
        TEnt *e = m->slot[i];
        if (e->hash == h && e->tlen == len && !memcmp(e->term, term, len)) return e;
        i = (i + 1) & (m->cap - 1);
    }
    TEnt *e = xmalloc(sizeof(TEnt));
    e->term = arena_alloc(&m->ar, (size_t)len + 1);
    memcpy(e->term, term, len);
    e->term[len] = 0;
    e->tlen = len;
    e->hash = h;
    e->n = 0; e->cap = 4;
    e->docs = xmalloc(sizeof(uint32_t) * 4);
    e->tfs = xmalloc(sizeof(uint32_t) * 4);
    m->slot[i] = e;
    m->used++; m->nent++;
    return e;
}
static void map_clear(Map *m) {
    for (size_t i = 0; i < m->cap; i++) {
        TEnt *e = m->slot[i];
        if (!e) continue;
        free(e->docs); free(e->tfs); free(e);
        m->slot[i] = NULL;
    }
    arena_free(&m->ar);
    m->used = m->nent = 0;
    m->posts = 0;
}
static void map_destroy(Map *m) {
    map_clear(m);
    free(m->slot);
    m->slot = NULL;
    m->cap = 0;
}

/* ================= seen ================= */
typedef struct { uint64_t *slot; size_t cap, n; } SeenSet;
static void seen_init(SeenSet *s, size_t expect) {
    size_t cap = 1u << 16;
    while (cap < expect * 2 && cap < (1u << 27)) cap <<= 1;
    s->cap = cap; s->n = 0;
    s->slot = xmalloc(cap * sizeof(uint64_t));
    memset(s->slot, 0, cap * sizeof(uint64_t));
}
static int seen_has(SeenSet *s, uint64_t h) {
    if (!h) h = 1;
    size_t i = (size_t)(h & (s->cap - 1));
    while (s->slot[i]) { if (s->slot[i] == h) return 1; i = (i + 1) & (s->cap - 1); }
    return 0;
}
static int seen_add(SeenSet *s, uint64_t h) {
    if (!h) h = 1;
    if ((s->n + 1) * 10 >= s->cap * 7) {
        size_t ncap = s->cap * 2;
        uint64_t *ns = xmalloc(ncap * sizeof(uint64_t));
        memset(ns, 0, ncap * sizeof(uint64_t));
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->slot[i]) continue;
            size_t j = (size_t)(s->slot[i] & (ncap - 1));
            while (ns[j]) j = (j + 1) & (ncap - 1);
            ns[j] = s->slot[i];
        }
        free(s->slot); s->slot = ns; s->cap = ncap;
    }
    size_t i = (size_t)(h & (s->cap - 1));
    while (s->slot[i]) { if (s->slot[i] == h) return 0; i = (i + 1) & (s->cap - 1); }
    s->slot[i] = h; s->n++;
    return 1;
}

/* ================= build ================= */
typedef struct {
    uint32_t ndocs;
    Buf docs, strs, body;
    Map map;
} Build;

typedef struct QNode { struct QNode *next; char url[2048]; int depth; } QNode;

typedef struct { char host[128]; struct timespec last; long delay_ms; } HostSlot;

typedef struct SiteRule {
    char host[128];
    char rules[48][160];
    int nrules;
    long delay_ms;
    int loaded;
} SiteRule;

typedef struct {
    char db[1024];
    SeenSet seen;
    SeenSet lib;          /* 库里已有 URL 的哈希：抓完入库前查一次，挡住跨会话重复收录 */
    FILE *seen_fp;
    pthread_mutex_t seen_mu, seg_mu, q_mu, host_mu, stat_mu;
    pthread_cond_t q_cv;
    QNode *qhead, *qtail;
    int qlen, active;
    int segno;
    uint32_t base;
    uint64_t fetched, indexed, failed, skipped;
    uint64_t dup_in_lib;  /* 命中库内已有 URL 而丢弃的页数 */
    int sites_only;
    char seedhost[32][128];
    int nseedhost;
    uint64_t max_pages;
    int max_depth;
    long delay_ms;
    int threads;
    HostSlot hosts[512];
    int nhosts;
    FILE *anchor_fp, *frontier_fp, *done_fp;
    pthread_mutex_t anchor_mu, frontier_mu, done_mu;
    SiteRule sites[256];
    int nsites;
    pthread_mutex_t site_mu;
} Ctx;

/* ================= robots.txt ================= */
static SiteRule *site_find(Ctx *c, const char *host, int create) {
    for (int i = 0; i < c->nsites; i++) if (!strcmp(c->sites[i].host, host)) return &c->sites[i];
    if (!create || c->nsites >= 256) return NULL;
    SiteRule *sr = &c->sites[c->nsites++];
    memset(sr, 0, sizeof(*sr));
    snprintf(sr->host, sizeof(sr->host), "%s", host);
    return sr;
}

static void robots_load(SiteRule *sr) {
    char url[512];
    HttpResponse r;
    memset(&r, 0, sizeof(r));
    snprintf(url, sizeof(url), "https://%s/robots.txt", sr->host);
    if (http_get(url, &r, 8000, 256u << 10) != 0) {
        http_free(&r);
        memset(&r, 0, sizeof(r));
        snprintf(url, sizeof(url), "http://%s/robots.txt", sr->host);
        if (http_get(url, &r, 8000, 256u << 10) != 0) { http_free(&r); return; }
    }
    if (r.status >= 400 || !r.body) { http_free(&r); return; }
    char *txt = xmalloc(r.len + 1);
    memcpy(txt, r.body, r.len);
    txt[r.len] = 0;
    int active = 0;
    char *save = NULL;
    for (char *line = strtok_r(txt, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        while (*line == ' ' || *line == '\t') line++;
        if (!strncasecmp(line, "user-agent:", 11)) {
            char *v = line + 11;
            while (*v == ' ' || *v == '\t') v++;
            active = (*v == '*' || !strncasecmp(v, "bearweb", 7));
            continue;
        }
        if (!active) continue;
        if (!strncasecmp(line, "disallow:", 9)) {
            char *v = line + 9;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = strlen(v);
            while (vl && (v[vl-1] == ' ' || v[vl-1] == '\t')) v[--vl] = 0;
            if (vl && sr->nrules < 48) snprintf(sr->rules[sr->nrules++], 160, "%s", v);
        } else if (!strncasecmp(line, "crawl-delay:", 12)) {
            double d = atof(line + 12);
            if (d > 0 && d < 30) sr->delay_ms = (long)(d * 1000);
        }
    }
    free(txt);
    http_free(&r);
}

static void url_path_of(const char *url, char *out, size_t n) {
    const char *p = strstr(url, "://");
    p = p ? strchr(p + 3, '/') : NULL;
    snprintf(out, n, "%s", p ? p : "/");
}

/* 返回 1 允许抓取；首次遇到站点时同步拉一次 robots.txt */
static int robots_allow(Ctx *c, const char *host, const char *path) {
    pthread_mutex_lock(&c->site_mu);
    SiteRule *sr = site_find(c, host, 1);
    if (!sr) { pthread_mutex_unlock(&c->site_mu); return 1; }
    int need_load = !sr->loaded;
    if (need_load) sr->loaded = 1;
    pthread_mutex_unlock(&c->site_mu);
    if (need_load) robots_load(sr);
    pthread_mutex_lock(&c->site_mu);
    for (int i = 0; i < sr->nrules; i++) {
        size_t rl = strlen(sr->rules[i]);
        if (rl && !strncmp(path, sr->rules[i], rl)) { pthread_mutex_unlock(&c->site_mu); return 0; }
    }
    pthread_mutex_unlock(&c->site_mu);
    return 1;
}

static void record_anchor(Ctx *c, const char *url, const char *anchor) {
    if (!c->anchor_fp || !anchor || !anchor[0]) return;
    size_t al = strlen(anchor);
    if (al < 2) return;
    if (al > 120) al = 120;
    while (al && ((unsigned char)anchor[al] & 0xC0) == 0x80) al--;
    if (!al) return;
    uint64_t h = hash64(url, strlen(url));
    if (!h) h = 1;
    uint32_t one = 1, len = (uint32_t)al;
    pthread_mutex_lock(&c->anchor_mu);
    fwrite(&h, sizeof(h), 1, c->anchor_fp);
    fwrite(&one, sizeof(one), 1, c->anchor_fp);
    fwrite(&len, sizeof(len), 1, c->anchor_fp);
    fwrite(anchor, 1, al, c->anchor_fp);
    fflush(c->anchor_fp);
    pthread_mutex_unlock(&c->anchor_mu);
}



static volatile time_t g_beat;   /* 最近一次“有进展”的时间戳，用于卡死看门狗 */

typedef struct { Ctx *c; Build b; } Worker;

static void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static void add_token_w(void *ctx, const char *term, uint32_t len, int weight) {
    Build *b = (Build *)ctx;
    if (len == 0 || len > 64) return;
    uint64_t h = hash64(term, len);
    TEnt *e = map_get(&b->map, term, (uint16_t)len, h);
    if (e->n && e->docs[e->n - 1] == b->ndocs) {
        e->tfs[e->n - 1] += (uint32_t)weight;
    } else {
        if (e->n == e->cap) {
            e->cap = e->cap ? e->cap * 2 : 4;
            e->docs = xrealloc(e->docs, sizeof(uint32_t) * e->cap);
            e->tfs = xrealloc(e->tfs, sizeof(uint32_t) * e->cap);
        }
        e->docs[e->n] = b->ndocs;
        e->tfs[e->n] = (uint32_t)weight;
        e->n++;
        b->map.posts++;
    }
}

typedef struct { Build *b; int weight; uint32_t n; } TokCtx;
static void tok_weight_cb(void *ctx, const char *term, uint32_t len) {
    TokCtx *t = (TokCtx *)ctx;
    add_token_w(t->b, term, len, t->weight);
    t->n += (uint32_t)t->weight;
}

static void index_field(Build *b, const char *s, size_t n, int weight, uint32_t *doclen) {
    TokCtx t = { b, weight, 0 };
    tokenize(s, n, tok_weight_cb, &t, NULL);
    *doclen += t.n;
}

/* ================= files ================= */
static int write_all(const char *path, const void *data, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    const uint8_t *p = data;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w <= 0) { close(fd); return -1; }
        off += (size_t)w;
    }
    close(fd);
    return 0;
}
static int mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (!len) return -1;
    for (size_t i = 1; i < len; i++) if (tmp[i] == '/') { tmp[i] = 0; mkdir(tmp, 0755); tmp[i] = '/'; }
    return mkdir(tmp, 0755);
}
static int rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char sub[4096];
        snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
        rm_rf(sub);
    }
    closedir(d);
    return rmdir(path);
}

/* ================= segment ================= */
static int cmp_ent(const void *a, const void *b) {
    const TEnt *x = *(TEnt *const *)a, *y = *(TEnt *const *)b;
    size_t m = x->tlen < y->tlen ? x->tlen : y->tlen;
    int c = memcmp(x->term, y->term, m);
    if (c) return c;
    return (int)x->tlen - (int)y->tlen;
}

static void flush_segment(Ctx *c, Build *b) {
    if (!b->ndocs) return;
    uint32_t nterms = 0;
    TEnt **ents = xmalloc(sizeof(TEnt *) * (b->map.nent ? b->map.nent : 1));
    for (size_t i = 0; i < b->map.cap; i++) if (b->map.slot[i]) ents[nterms++] = b->map.slot[i];
    qsort(ents, nterms, sizeof(TEnt *), cmp_ent);

    Buf recs, post;
    buf_init(&recs);
    buf_init(&post);
    uint64_t *offs = xmalloc(sizeof(uint64_t) * (size_t)(nterms + 1));
    for (uint32_t i = 0; i < nterms; i++) {
        TEnt *e = ents[i];
        offs[i] = recs.len;
        uint16_t tl = e->tlen;
        buf_add(&recs, &tl, 2);
        buf_add(&recs, e->term, e->tlen);
        uint32_t df = e->n;
        uint64_t poff = post.len;
        uint32_t prev = 0;
        for (uint32_t k = 0; k < e->n; k++) {
            buf_vint(&post, (uint64_t)(e->docs[k] - prev));
            prev = e->docs[k];
            buf_vint(&post, e->tfs[k]);
        }
        uint32_t plen = (uint32_t)(post.len - poff);
        buf_add(&recs, &df, 4);
        buf_add(&recs, &poff, 8);
        buf_add(&recs, &plen, 4);
    }
    offs[nterms] = recs.len;

    uint64_t hdr = 16 + (uint64_t)sizeof(uint64_t) * (nterms + 1);
    Buf terms;
    buf_init(&terms);
    uint32_t magic = TERM_MAGIC;
    buf_add(&terms, &magic, 4);
    buf_add(&terms, &nterms, 4);
    buf_add(&terms, &hdr, 8);
    for (uint32_t i = 0; i <= nterms; i++) { uint64_t v = hdr + offs[i]; buf_add(&terms, &v, 8); }
    buf_add(&terms, recs.p, recs.len);

    uint64_t dlsum = 0;
    for (uint32_t d = 0; d < b->ndocs; d++) {
        uint32_t dl;
        memcpy(&dl, b->docs.p + (size_t)d * DOCREC, 4);
        dlsum += dl;
    }
    double avgdl = (double)dlsum / (double)b->ndocs;

    pthread_mutex_lock(&c->seg_mu);
    int segno = c->segno++;
    uint32_t base = c->base;
    c->base += b->ndocs;
    pthread_mutex_unlock(&c->seg_mu);

    char segdir[1200], p1[1300];
    snprintf(segdir, sizeof(segdir), "%s/seg%06d", c->db, segno);
    mkdir_p(segdir);
#define W(name, buf) do { snprintf(p1, sizeof(p1), "%s/%s", segdir, name); write_all(p1, (buf).p, (buf).len); } while (0)
    W("terms.dat", terms);
    W("post.dat", post);
    W("docs.dat", b->docs);
    W("strs.dat", b->strs);
    W("body.dat", b->body);
#undef W
    snprintf(p1, sizeof(p1), "%s/seg.meta", segdir);
    Buf meta;
    buf_init(&meta);
    buf_printf(&meta, "docs=%u\nbase=%u\nterms=%u\navgdl=%.6f\n", b->ndocs, base, nterms, avgdl);
    write_all(p1, meta.p, meta.len);
    buf_free(&meta);

    g_beat = time(NULL);
    fprintf(stderr, "  [seg%06d] pages=%u terms=%u base=%u\n", segno, b->ndocs, nterms, base);

    buf_free(&terms); buf_free(&recs); buf_free(&post);
    free(offs); free(ents);
    b->ndocs = 0;
    b->docs.len = b->strs.len = b->body.len = 0;
    map_clear(&b->map);
}

/* ================= 主题过滤 ================= */
int g_topic_ai = 0;

static int has_word_ci(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nl)) continue;
        int leftOk = (p == hay) || !isalnum((unsigned char)p[-1]);
        int rightOk = !isalnum((unsigned char)p[nl]);
        if (leftOk && rightOk) return 1;
    }
    return 0;
}

/* 只收 AI 相关页面：中文词直接找子串，英文词按单词边界找 */
static int topic_ai_match(const char *title, const char *text, size_t textlen) {
    static const char *cn[] = {
        "人工智能","机器学习","深度学习","神经网络","大模型","大语言模型","语言模型",
        "生成式","生成模型","扩散模型","多模态","强化学习","智能体","算力","推理",
        "微调","提示词","具身智能","计算机视觉","语音识别","图像生成","文生图","数字人",
        "智算","模型训练","预训练","对齐","智能驾驶","机器人","AI"
    };
    static const char *en[] = {
        "machine learning","deep learning","neural","transformer","language model",
        "generative","diffusion","llm","gpt","reinforcement learning","computer vision",
        "artificial intelligence","foundation model","fine-tun","embedding","agent"
    };
    size_t cap = textlen < 3000 ? textlen : 3000;
    char head[3100];
    memcpy(head, text, cap);
    head[cap] = 0;
    for (size_t i = 0; i < sizeof(cn) / sizeof(cn[0]); i++) {
        if (title && strstr(title, cn[i])) return 1;
        if (strstr(head, cn[i])) return 1;
    }
    for (size_t i = 0; i < sizeof(en) / sizeof(en[0]); i++) {
        if (title && has_word_ci(title, en[i])) return 1;
        if (has_word_ci(head, en[i])) return 1;
    }
    return 0;
}

/* ================= page indexing ================= */
static void index_page(Build *b, const char *url, const char *title, const char *text,
                       size_t textlen, uint64_t fetched, uint32_t date) {
    uint8_t rec[DOCREC];
    memset(rec, 0, sizeof(rec));

    uint32_t doclen = 0;
    uint64_t titleoff = b->strs.len;
    uint32_t titlelen = (uint32_t)strlen(title);
    buf_add(&b->strs, title, titlelen);
    uint64_t urloff = b->strs.len;
    uint32_t urllen = (uint32_t)strlen(url);
    buf_add(&b->strs, url, urllen);
    uint64_t textoff = b->body.len;
    uint32_t tlen = textlen > (120u << 10) ? (120u << 10) : (uint32_t)textlen;
    while (tlen > 0 && ((unsigned char)text[tlen] & 0xC0) == 0x80) tlen--;
    buf_add(&b->body, text, tlen);

    index_field(b, title, titlelen, 3, &doclen);
    index_field(b, url, urllen, 1, &doclen);
    index_field(b, text, tlen, 1, &doclen);

    put_u32(rec + 0, doclen);
    put_u32(rec + 4, titlelen);
    put_u64(rec + 8, titleoff);
    put_u32(rec + 16, urllen);
    put_u32(rec + 20, 0);
    put_u64(rec + 24, urloff);
    put_u32(rec + 32, tlen);
    put_u32(rec + 36, date);
    put_u64(rec + 40, textoff);
    put_u64(rec + 48, fetched);
    put_u64(rec + 56, 0);
    buf_add(&b->docs, rec, DOCREC);
    b->ndocs++;
}

/* ================= frontier ================= */
static void q_push(Ctx *c, const char *url, int depth, int persist) {
    QNode *n = xmalloc(sizeof(QNode));
    snprintf(n->url, sizeof(n->url), "%s", url);
    n->depth = depth;
    n->next = NULL;
    pthread_mutex_lock(&c->q_mu);
    if (c->qtail) c->qtail->next = n; else c->qhead = n;
    c->qtail = n;
    c->qlen++;
    pthread_cond_signal(&c->q_cv);
    pthread_mutex_unlock(&c->q_mu);
    /* 断点恢复出来的积压队列不重复落盘：否则退出时会把同一批 URL 又写回
       frontier.dat，下次 resume 再原样重复，文件只增不减。 */
    if (persist && c->frontier_fp) {
        pthread_mutex_lock(&c->frontier_mu);
        fprintf(c->frontier_fp, "%d\t%s\n", depth, url);
        pthread_mutex_unlock(&c->frontier_mu);
    }
}

static void wait_host(Ctx *c, const char *host) {
    /* 本站点专用延时（robots 的 Crawl-delay），与全局下限取大，整体封顶 5 秒 */
    long ms = c->delay_ms;
    pthread_mutex_lock(&c->site_mu);
    for (int i = 0; i < c->nsites; i++)
        if (!strcmp(c->sites[i].host, host) && c->sites[i].delay_ms > ms) ms = c->sites[i].delay_ms;
    pthread_mutex_unlock(&c->site_mu);
    if (ms > 5000) ms = 5000;

    for (;;) {
        long need = 0;
        pthread_mutex_lock(&c->host_mu);
        int idx = -1;
        for (int i = 0; i < c->nhosts && i < 512; i++)
            if (!strcmp(c->hosts[i].host, host)) { idx = i; break; }
        if (idx < 0 && c->nhosts < 512) {
            idx = c->nhosts++;
            snprintf(c->hosts[idx].host, sizeof(c->hosts[idx].host), "%s", host);
            clock_gettime(CLOCK_MONOTONIC, &c->hosts[idx].last);
            c->hosts[idx].last.tv_sec -= 10;
        }
        if (idx >= 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long long elapsed = (long long)(now.tv_sec - c->hosts[idx].last.tv_sec) * 1000 +
                                (now.tv_nsec - c->hosts[idx].last.tv_nsec) / 1000000;
            if (elapsed >= ms) {
                c->hosts[idx].last = now;
            } else {
                need = ms - (long)elapsed;
            }
        }
        pthread_mutex_unlock(&c->host_mu);
        if (need <= 0) return;
        struct timespec ts = { need / 1000, (need % 1000) * 1000000 };
        nanosleep(&ts, NULL);
    }
}

typedef struct { Worker *w; int depth; } LinkCtx;

/* 站点限于种子域（含子域），避免从新闻站扩散到全网慢站 */
static int host_in_seeds(Ctx *c, const char *url) {
    if (!c->sites_only) return 1;
    char h[160];
    if (url_host_of(url, h, sizeof(h)) != 0) return 0;
    for (int i = 0; i < c->nseedhost; i++) {
        const char *s = c->seedhost[i];
        size_t sl = strlen(s);
        size_t hl = strlen(h);
        if (hl == sl && !strcmp(h, s)) return 1;
        if (hl > sl && h[hl - sl - 1] == '.' && !strcmp(h + hl - sl, s)) return 1;
    }
    return 0;
}

static void collect_link2(void *ctx, const char *url, const char *anchor) {
    LinkCtx *lc = (LinkCtx *)ctx;
    Worker *w = lc->w;
    Ctx *c = w->c;
    if (__atomic_load_n(&c->fetched, __ATOMIC_RELAXED) >= c->max_pages) return;
    if (lc->depth + 1 > c->max_depth) return;
    if (!url_is_interesting(url)) return;
    if (!host_in_seeds(c, url)) return;
    record_anchor(c, url, anchor);
    uint64_t h = hash64(url, strlen(url));
    pthread_mutex_lock(&c->seen_mu);
    int add = seen_add(&c->seen, h);
    if (add && c->seen_fp) { fwrite(&h, sizeof(h), 1, c->seen_fp); fflush(c->seen_fp); }
    pthread_mutex_unlock(&c->seen_mu);
    if (add) {
        q_push(c, url, lc->depth + 1, 1);
    }
}

/* ================= worker ================= */

static void progress(Ctx *c) {
    static time_t last = 0;
    static pthread_mutex_t pm = PTHREAD_MUTEX_INITIALIZER;
    time_t now = time(NULL);
    g_beat = now;
    if (now - last < 5) return;
    pthread_mutex_lock(&pm);
    if (now - last >= 5) {
        last = now;
        fprintf(stderr, "  fetched=%llu indexed=%llu queue=%d\n",
                (unsigned long long)c->fetched, (unsigned long long)c->indexed, c->qlen);
    }
    pthread_mutex_unlock(&pm);
}

static void record_done(Ctx *c, const char *url) {
    if (!c->done_fp) return;
    uint64_t h = hash64(url, strlen(url));
    if (!h) h = 1;
    pthread_mutex_lock(&c->done_mu);
    fwrite(&h, sizeof(h), 1, c->done_fp);
    fflush(c->done_fp);
    pthread_mutex_unlock(&c->done_mu);
}

static void crawl_one(Worker *w, const char *url, int depth) {
    Ctx *c = w->c;
    char host[128];
    if (url_host_of(url, host, sizeof(host)) != 0) return;
    char upath[1024];
    url_path_of(url, upath, sizeof(upath));
    if (!robots_allow(c, host, upath)) return;
    wait_host(c, host);

    HttpResponse r;
    memset(&r, 0, sizeof(r));
    record_done(c, url);
    if (http_get(url, &r, 15000, 3u << 20) != 0) {
        __atomic_add_fetch(&c->failed, 1, __ATOMIC_RELAXED);
        http_free(&r);
        return;
    }
    __atomic_add_fetch(&c->fetched, 1, __ATOMIC_RELAXED);
    if (!strcasestr(r.ctype, "html")) { http_free(&r); return; }

    HtmlDoc doc;
    if (html_parse(r.body, r.len, url, r.ctype, &doc) != 0) {
        http_free(&r);
        return;
    }
    if (g_topic_ai && !topic_ai_match(doc.title, doc.text, doc.textlen)) {
        __atomic_add_fetch(&c->skipped, 1, __ATOMIC_RELAXED);
        if (depth < c->max_depth) {
            LinkCtx lc = { w, depth };
            html_links(r.body, r.len, url, r.ctype, collect_link2, &lc);
        }
        html_free(&doc);
        http_free(&r);
        return;
    }
    if (doc.textlen > 80) {
        uint64_t uh = hash64(url, strlen(url));
        pthread_mutex_lock(&c->seg_mu);
        int isnew = !seen_has(&c->lib, uh);
        if (isnew) seen_add(&c->lib, uh);
        pthread_mutex_unlock(&c->seg_mu);
        if (!isnew) {
            /* 已经在库里：不再收一遍，但链接照爬，别把广度断掉 */
            __atomic_add_fetch(&c->dup_in_lib, 1, __ATOMIC_RELAXED);
            if (depth < c->max_depth) {
                LinkCtx lc = { w, depth };
                html_links(r.body, r.len, url, r.ctype, collect_link2, &lc);
            }
            html_free(&doc);
            http_free(&r);
            return;
        }
        uint32_t pdate = html_date(r.body, r.len, url);
        index_page(&w->b, url, doc.title, doc.text, doc.textlen, (uint64_t)time(NULL), pdate);
        __atomic_add_fetch(&c->indexed, 1, __ATOMIC_RELAXED);
        progress(c);
        if (w->b.ndocs >= 60 || w->b.body.len >= (8u << 20) || w->b.map.posts >= 120000)
            flush_segment(c, &w->b);
    }
    if (depth < c->max_depth) {
        LinkCtx lc = { w, depth };
        html_links(r.body, r.len, url, r.ctype, collect_link2, &lc);
    }
    html_free(&doc);
    http_free(&r);
}

static void *worker_main(void *arg) {
    Worker *w = (Worker *)arg;
    Ctx *c = w->c;
    for (;;) {
        pthread_mutex_lock(&c->q_mu);
        while (!c->qhead && c->active > 0) pthread_cond_wait(&c->q_cv, &c->q_mu);
        if (!c->qhead) { pthread_mutex_unlock(&c->q_mu); break; }
        QNode *n = c->qhead;
        c->qhead = n->next;
        if (!c->qhead) c->qtail = NULL;
        c->qlen--;
        if (!host_in_seeds(c, n->url)) { free(n); pthread_mutex_unlock(&c->q_mu); continue; }
        c->active++;
        pthread_mutex_unlock(&c->q_mu);

        if (__atomic_load_n(&c->fetched, __ATOMIC_RELAXED) < c->max_pages)
            crawl_one(w, n->url, n->depth);
        free(n);

        pthread_mutex_lock(&c->q_mu);
        c->active--;
        if (!c->qhead && c->active == 0) pthread_cond_broadcast(&c->q_cv);
        pthread_mutex_unlock(&c->q_mu);
    }
    flush_segment(c, &w->b);
    return NULL;
}

/* ================= command ================= */
static void load_seen(Ctx *c) {
    char p[1200];
    snprintf(p, sizeof(p), "%s/seen.dat", c->db);
    int fd = open(p, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size >= 8) {
        uint64_t *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m != MAP_FAILED) {
            for (size_t i = 0; i < (size_t)st.st_size / 8; i++) seen_add(&c->seen, m[i]);
            munmap(m, (size_t)st.st_size);
        }
    }
    close(fd);
}

static void write_info(Ctx *c, const char *dbdir, char **seeds, int nseeds) {
    char p[1200];
    snprintf(p, sizeof(p), "%s/INFO", dbdir);
    Buf info;
    buf_init(&info);
    buf_printf(&info, "bearweb %s\nupdated=%ld\nthis_run=%llu\nfailed=%llu\nsegs=%d\nseeds=",
               BW_VERSION, (long)time(NULL), (unsigned long long)c->indexed,
               (unsigned long long)c->failed, c->segno);
    for (int i = 0; i < nseeds; i++) buf_printf(&info, "%s%s", i ? "," : "", seeds[i]);
    buf_str(&info, "\n");
    write_all(p, info.p, info.len);
    buf_free(&info);
}

int cmd_crawl(const char *dbdir, char **seeds, int nseeds, int max_pages, int depth,
              int threads, double delay_ms, int rebuild) {
    Ctx c;
    memset(&c, 0, sizeof(c));
    snprintf(c.db, sizeof(c.db), "%s", dbdir);
    c.max_pages = max_pages > 0 ? (uint64_t)max_pages : 2000;
    c.max_depth = depth >= 0 ? depth : 2;   /* -1 才是"没指定"，0 表示只抓种子 */
    c.threads = threads > 0 ? threads : 4;
    if (c.threads > 20) c.threads = 20;
    c.delay_ms = delay_ms > 0 ? (long)delay_ms : 300;

    if (rebuild) rm_rf(dbdir);
    mkdir_p(dbdir);

    pthread_mutex_init(&c.seen_mu, NULL);
    pthread_mutex_init(&c.seg_mu, NULL);
    pthread_mutex_init(&c.q_mu, NULL);
    pthread_mutex_init(&c.host_mu, NULL);
    pthread_mutex_init(&c.stat_mu, NULL);
    pthread_cond_init(&c.q_cv, NULL);

    int nseg = 0;
    DIR *d = opendir(dbdir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) if (!strncmp(de->d_name, "seg", 3)) nseg++;
        closedir(d);
    }
    c.segno = nseg;
    for (int i = 0; i < nseg; i++) {
        char p[1300];
        snprintf(p, sizeof(p), "%s/seg%06d/seg.meta", dbdir, i);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        char line[256];
        unsigned nd = 0, base = 0;
        while (fgets(line, sizeof(line), f)) {
            sscanf(line, "docs=%u", &nd);
            sscanf(line, "base=%u", &base);
        }
        fclose(f);
        if (base + nd > c.base) c.base = base + nd;
    }
    c.sites_only = getenv("BW_SITES_ONLY") != NULL;
    for (int i = 0; i < nseeds && c.nseedhost < 32; i++) {
        char h[128];
        if (url_host_of(seeds[i], h, sizeof(h)) == 0 && h[0]) {
            int dup = 0;
            for (int k = 0; k < c.nseedhost; k++) if (!strcmp(c.seedhost[k], h)) { dup = 1; break; }
            if (!dup) snprintf(c.seedhost[c.nseedhost++], 128, "%s", h);
        }
    }
    fprintf(stderr, "bearweb: db=%s segs=%d base=%u threads=%d max=%llu depth=%d sites_only=%d\n",
            dbdir, nseg, c.base, c.threads, (unsigned long long)c.max_pages, c.max_depth, c.sites_only);

    seen_init(&c.seen, 1 << 20);
    load_seen(&c);

    /* 库内已有 URL 全量装进一个哈希集合。没有这步，同一篇文章只要换一次
       抓取会话就会被再收一遍——增量跑得越勤，重复越多。 */
    seen_init(&c.lib, (size_t)c.base + 1024);
    {
        Db ldb;
        if (!rebuild && db_open(&ldb, dbdir) == 0) {
            for (int i = 0; i < ldb.nseg; i++) {
                for (uint32_t k = 0; k < ldb.segs[i].ndocs; k++) {
                    DocInfo di;
                    doc_get(&ldb.segs[i], k, &di);
                    if (di.url && di.urllen) seen_add(&c.lib, hash64(di.url, di.urllen));
                }
            }
            fprintf(stderr, "bearweb: 库内已有 %zu 条 URL 参与去重\n", c.lib.n);
            db_close(&ldb);
        }
    }
    {
        char sp[1300];
        snprintf(sp, sizeof(sp), "%s/seen.dat", c.db);
        c.seen_fp = fopen(sp, "ab");
        snprintf(sp, sizeof(sp), "%s/anchor.dat", c.db);
        c.anchor_fp = fopen(sp, "ab");
        snprintf(sp, sizeof(sp), "%s/frontier.dat", c.db);
        c.frontier_fp = fopen(sp, "ab");
        snprintf(sp, sizeof(sp), "%s/done.dat", c.db);
        c.done_fp = fopen(sp, "ab");
    }
    pthread_mutex_init(&c.frontier_mu, NULL);
    pthread_mutex_init(&c.done_mu, NULL);

    /* 断点续爬：done.dat 记已抓哈希，frontier.dat 记待抓队列 */
    SeenSet done;
    seen_init(&done, 1 << 20);
    {
        char dp[1300];
        snprintf(dp, sizeof(dp), "%s/done.dat", c.db);
        int fd = open(dp, O_RDONLY);
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0 && st.st_size >= 8) {
                uint64_t *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
                if (m != MAP_FAILED) {
                    for (size_t i = 0; i < (size_t)st.st_size / 8; i++) seen_add(&done, m[i]);
                    munmap(m, (size_t)st.st_size);
                }
            }
            close(fd);
        }
    }
    {
        char fp[1300];
        snprintf(fp, sizeof(fp), "%s/frontier.dat", c.db);
        FILE *f = g_no_resume ? NULL : fopen(fp, "r");
        if (g_no_resume) fprintf(stderr, "no-resume: 跳过 frontier 积压队列\n");
        if (f) {
            char line[2200];
            int resumed = 0;
            /* 最多恢复 2000 条：这个文件曾经涨到 95MB / 181 万行，前 20 万条
               全被塞进队列，--max 的配额直接吃光，新种子一条都排不上。
               积压队列本来就是"没抓完的"，恢复太多只会挤掉真正的新活。 */
            while (fgets(line, sizeof(line), f) && resumed < 2000) {
                char *tab = strchr(line, '\t');
                if (!tab) continue;
                *tab = 0;
                int dep = atoi(line);
                char *u = tab + 1;
                size_t ul = strlen(u);
                while (ul && (u[ul-1] == '\n' || u[ul-1] == '\r')) u[--ul] = 0;
                if (!ul) continue;
                uint64_t h = hash64(u, ul);
                if (seen_has(&done, h)) continue;
                char *nu = url_normalize(u);
                if (!nu) continue;
                q_push(&c, nu, dep, 0);
                free(nu);
                resumed++;
            }
            fclose(f);
            if (resumed) fprintf(stderr, "resume: 从 frontier 恢复 %d 条待抓链接\n", resumed);
        }
    }
    free(done.slot);
    pthread_mutex_init(&c.anchor_mu, NULL);
    pthread_mutex_init(&c.site_mu, NULL);

    for (int i = 0; i < nseeds; i++) {
        char *u = url_normalize(seeds[i]);
        if (!u) { fprintf(stderr, "seed invalid: %s\n", seeds[i]); continue; }
        uint64_t h = hash64(u, strlen(u));
        pthread_mutex_lock(&c.seen_mu);
        int add = seen_add(&c.seen, h);
        if (add && c.seen_fp) { fwrite(&h, sizeof(h), 1, c.seen_fp); fflush(c.seen_fp); }
        pthread_mutex_unlock(&c.seen_mu);
        /* --refetch：seen.dat 里的历史记录一律不作数。原因见 README：
           种子一入队就写进 seen.dat，哪怕后面抓取超时、正文抽取失败，
           这个 URL 也会被永久判重——InfoQ、36氪 就是这么整批丢掉的。
           判重改成只看"是不是已经在库里"。 */
        /* --force：连"已入库"都不管，种子无条件入队。用来重抓索引页——
           页面本身会被 dup_in_lib 记一次，但它身上的链接照样会被抓，
           这才是"重新发现新文章"的唯一入口。 */
        if (g_force) {
            q_push(&c, u, 0, 1);
        } else if (g_refetch) {
            int inlib = seen_has(&c.lib, h);
            if (!inlib) q_push(&c, u, 0, 1);
        } else if (add) {
            q_push(&c, u, 0, 1);
        }
        free(u);
    }

    time_t t0 = time(NULL);
    Worker *ws = xmalloc(sizeof(Worker) * (size_t)c.threads);
    pthread_t *tids = xmalloc(sizeof(pthread_t) * (size_t)c.threads);
    unsigned char *started = xmalloc((size_t)c.threads);
    memset(started, 0, (size_t)c.threads);
    for (int i = 0; i < c.threads; i++) {
        ws[i].c = &c;
        memset(&ws[i].b, 0, sizeof(Build));
        buf_init(&ws[i].b.docs);
        buf_init(&ws[i].b.strs);
        buf_init(&ws[i].b.body);
        map_init(&ws[i].b.map);
        started[i] = pthread_create(&tids[i], NULL, worker_main, &ws[i]) == 0;
    }

    g_beat = time(NULL);
    int joined = 0;
    for (int i = 0; i < c.threads; i++) {
        if (!started[i]) continue;
        for (;;) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 3;
            if (pthread_timedjoin_np(tids[i], NULL, &ts) == 0) { joined++; break; }
            if (time(NULL) - g_beat > 300) {
                fprintf(stderr, "\n看门狗: 连续 300 秒无进展，按当前已落盘数据收尾\n");
                write_info(&c, dbdir, seeds, nseeds);
                _exit(0);
            }
        }
    }

    for (int i = 0; i < c.threads; i++) {
        map_destroy(&ws[i].b.map);
        buf_free(&ws[i].b.docs);
        buf_free(&ws[i].b.strs);
        buf_free(&ws[i].b.body);
    }
    free(ws); free(tids); free(started);

    if (c.seen_fp) fclose(c.seen_fp);
    if (c.anchor_fp) fclose(c.anchor_fp);
    if (c.frontier_fp) fclose(c.frontier_fp);
    if (c.done_fp) fclose(c.done_fp);

    write_info(&c, dbdir, seeds, nseeds);

    fprintf(stderr, "done in %lds: fetched=%llu indexed=%llu dup=%llu failed=%llu segs=%d\n",
            (long)(time(NULL) - t0), (unsigned long long)c.fetched,
            (unsigned long long)c.indexed, (unsigned long long)c.dup_in_lib,
            (unsigned long long)c.failed, c.segno);
    free(c.seen.slot);
    free(c.lib.slot);
    return 0;
}

/* ================= 离线语料导入 ================= */
/* 一行一条：url \t yyyymmdd \t 标题 \t 正文（换行写成 "\n"）。
   给 arXiv、论文库、自己抓的 JSON 之类外部语料一个入库入口，不需要跑爬虫。 */
static void unescape(char *s) {
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '\\' && p[1] == 'n') { *o++ = '\n'; p++; }
        else if (*p == '\\' && p[1] == 't') { *o++ = '\t'; p++; }
        else *o++ = *p;
    }
    *o = 0;
}

int cmd_import(const char *dbdir, const char *path) { return cmd_import2(dbdir, path, 60); }

int cmd_import2(const char *dbdir, const char *path, int per_seg) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "bearweb: 打不开语料文件 %s\n", path); return 1; }

    Ctx c;
    memset(&c, 0, sizeof(c));
    snprintf(c.db, sizeof(c.db), "%s", dbdir);
    pthread_mutex_init(&c.seg_mu, NULL);
    mkdir_p(dbdir);

    int nseg = 0;
    DIR *d = opendir(dbdir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) if (!strncmp(de->d_name, "seg", 3)) nseg++;
        closedir(d);
    }
    c.segno = nseg;
    for (int i = 0; i < nseg; i++) {
        char p[1300];
        snprintf(p, sizeof(p), "%s/seg%06d/seg.meta", dbdir, i);
        FILE *mf = fopen(p, "r");
        if (!mf) continue;
        char line[256];
        unsigned nd = 0, base = 0;
        while (fgets(line, sizeof(line), mf)) {
            sscanf(line, "docs=%u", &nd);
            sscanf(line, "base=%u", &base);
        }
        fclose(mf);
        if (base + nd > c.base) c.base = base + nd;
    }

    Worker w;
    memset(&w, 0, sizeof(w));
    w.c = &c;
    buf_init(&w.b.docs);
    buf_init(&w.b.strs);
    buf_init(&w.b.body);
    map_init(&w.b.map);

    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    uint64_t added = 0, skipped = 0;
    while ((n = getline(&line, &cap, f)) > 0) {
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n < 8) continue;
        char *p1 = strchr(line, '\t');
        if (!p1) { skipped++; continue; }
        *p1++ = 0;
        char *p2 = strchr(p1, '\t');
        if (!p2) { skipped++; continue; }
        *p2++ = 0;
        char *p3 = strchr(p2, '\t');
        if (!p3) { skipped++; continue; }
        *p3++ = 0;
        unescape(p3);
        uint32_t date = (uint32_t)strtoul(p1, NULL, 10);
        index_page(&w.b, line, p2, p3, strlen(p3), (uint64_t)time(NULL), date);
        added++;
        if ((int)w.b.ndocs >= per_seg) flush_segment(&c, &w.b);
    }
    flush_segment(&c, &w.b);
    map_destroy(&w.b.map);
    buf_free(&w.b.docs);
    buf_free(&w.b.strs);
    buf_free(&w.b.body);
    free(line);
    fclose(f);

    char ip[1300];
    snprintf(ip, sizeof(ip), "%s/INFO", dbdir);
    FILE *info = fopen(ip, "w");
    if (info) {
        fprintf(info, "bearweb %s\nupdated=%ld\nimported=%llu\nskipped=%llu\nsegs=%d\n",
                BW_VERSION, (long)time(NULL), (unsigned long long)added,
                (unsigned long long)skipped, c.segno);
        fclose(info);
    }
    printf("imported %llu pages, skipped %llu, segs=%d\n",
           (unsigned long long)added, (unsigned long long)skipped, c.segno);
    return 0;
}
