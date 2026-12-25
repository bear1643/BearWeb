#include "bearlive.h"
#include "net.h"
#include "common.h"
#include <pthread.h>
#include <time.h>
#include <ctype.h>

#define BL_VERSION BW_VERSION   /* 库版本跟包版本走，一眼对得上 */

/* 大小写无关子串查找（query.c 里那份是 static，这里自带一份，so 不依赖可执行文件内部符号） */
static const char *mem_find_ci_local(const char *h, size_t hn, const char *nd, size_t nn) {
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
#define MAX_FEEDS 16
#define MAX_ITEMS 2048
#define MAX_TOK   16

typedef struct { const char *name; const char *url; } Feed;

/* 源名/URL 拷贝进自有静态缓冲，而不是指向 set_feeds 入参缓冲的内部指针：
   否则下次覆写该缓冲后，旧条目仍悬在已被改写的区域，内容会错乱。 */
static char g_feed_name[MAX_FEEDS][64];
static char g_feed_url[MAX_FEEDS][256];
static Feed g_feeds[MAX_FEEDS];
static int g_nfeeds = 6;
static pthread_mutex_t g_feeds_mu = PTHREAD_MUTEX_INITIALIZER;

static void feeds_init(void) {
    static const struct { const char *n; const char *u; } def[MAX_FEEDS] = {
        { "量子位",   "https://www.qbitai.com/feed" },
        { "爱范儿",   "https://www.ifanr.com/feed" },
        { "IT之家",   "https://www.ithome.com/rss/" },
        { "雷峰网",   "https://www.leiphone.com/feed" },
        { "钛媒体",   "https://www.tmtpost.com/rss" },
        { "Solidot", "https://www.solidot.org/index.rss" },
    };
    for (int i = 0; i < MAX_FEEDS; i++) {
        snprintf(g_feed_name[i], sizeof(g_feed_name[i]), "%s", def[i].n ? def[i].n : "");
        snprintf(g_feed_url[i], sizeof(g_feed_url[i]), "%s", def[i].u ? def[i].u : "");
        g_feeds[i].name = g_feed_name[i];
        g_feeds[i].url = g_feed_url[i];
    }
}

const char *bear_live_version(void) { return BL_VERSION; }

typedef struct {
    char title[256];
    char url[768];
    char desc[2048];
    char date[16];
    int  site;
    int  score;
} Item;

/* ---------------- 字符串小工具 ---------------- */

static void cp(char *dst, size_t cap, const char *src, size_t n) {
    if (cap == 0) return;
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}


/* 去标签 + 解实体，写进 out；返回长度 */
static size_t strip_tags(const char *s, size_t n, char *out, size_t cap) {
    size_t o = 0;
    int in_tag = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        /* CDATA 里的内容要原样留下，不能当成标签吃掉 */
        if (c == '<' && i + 9 <= n && !memcmp(s + i, "<![CDATA[", 9)) { i += 8; continue; }
        if (c == ']' && i + 3 <= n && !memcmp(s + i, "]]>", 3)) { i += 2; continue; }
        if (c == '<') { in_tag = 1; continue; }
        if (c == '>') { in_tag = 0; out[o++] = ' '; continue; }
        if (in_tag) continue;
        if (c == '&') {
            /* 常见实体，其余原样保留 & */
            struct { const char *k; char v; } E[] = {
                { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' },
                { "&quot;", '"' }, { "&#39;", '\'' }, { "&apos;", '\'' }, { "&nbsp;", ' ' },
            };
            int done = 0;
            for (size_t k = 0; k < sizeof(E) / sizeof(E[0]); k++) {
                size_t kl = strlen(E[k].k);
                if (i + kl <= n && !memcmp(s + i, E[k].k, kl)) {
                    out[o++] = E[k].v;
                    i += kl - 1;
                    done = 1;
                    break;
                }
            }
            if (!done && i + 2 < n && s[i+1] == '#') {
                /* &#8217; / &#x2019; 这类，解成 UTF-8 */
                int hex = (s[i+2] == 'x' || s[i+2] == 'X');
                size_t k = i + (hex ? 3 : 2);
                unsigned long cp = 0;
                size_t d0 = k;
                while (k < n && ((hex && isxdigit((unsigned char)s[k])) || (!hex && isdigit((unsigned char)s[k])))) {
                    cp = cp * (hex ? 16 : 10) + (unsigned long)(hex ?
                         (isdigit((unsigned char)s[k]) ? s[k] - '0' : (tolower((unsigned char)s[k]) - 'a' + 10)) :
                         s[k] - '0');
                    k++;
                }
                if (k > d0 && k < n && s[k] == ';' && cp && cp < 0x110000) {
                    char u8[4]; int ul = 0;
                    if (cp < 0x80) u8[ul++] = (char)cp;
                    else if (cp < 0x800) { u8[ul++] = (char)(0xC0 | (cp >> 6)); u8[ul++] = (char)(0x80 | (cp & 0x3F)); }
                    else if (cp < 0x10000) { u8[ul++] = (char)(0xE0 | (cp >> 12)); u8[ul++] = (char)(0x80 | ((cp >> 6) & 0x3F)); u8[ul++] = (char)(0x80 | (cp & 0x3F)); }
                    else { u8[ul++] = (char)(0xF0 | (cp >> 18)); u8[ul++] = (char)(0x80 | ((cp >> 12) & 0x3F)); u8[ul++] = (char)(0x80 | ((cp >> 6) & 0x3F)); u8[ul++] = (char)(0x80 | (cp & 0x3F)); }
                    if (o + (size_t)ul + 1 < cap) { memcpy(out + o, u8, (size_t)ul); o += (size_t)ul; }
                    i = k;
                    done = 1;
                }
            }
            if (!done) out[o++] = '&';
            continue;
        }
        if (c == '\n' || c == '\r' || c == '\t') { out[o++] = ' '; continue; }
        if (c >= 0x20) out[o++] = (char)c;
    }
    out[o] = 0;
    /* 压掉连续空格 */
    size_t w = 0;
    int last_space = 1;
    for (size_t i = 0; i < o; i++) {
        if (out[i] == ' ') { if (last_space) continue; last_space = 1; out[w++] = ' '; }
        else { last_space = 0; out[w++] = out[i]; }
    }
    while (w && out[w - 1] == ' ') w--;
    out[w] = 0;
    return w;
}

/* 在 [lo,hi) 里找 <tag ...> ... </tag>，返回内容起点/长度 */
static int tag_block(const char *s, size_t n, const char *tag, size_t from,
                     const char **body, size_t *blen, size_t *next) {
    char open[32], close[32];
    snprintf(open, sizeof(open), "<%s", tag);
    snprintf(close, sizeof(close), "</%s>", tag);
    size_t ol = strlen(open);
    size_t p = from;
    while (p + ol <= n) {
        const char *q = mem_find_ci_local(s + p, n - p, open, ol);
        if (!q) return 0;
        size_t st = (size_t)(q - s);
        const char *gt = memchr(s + st, '>', n - st);
        if (!gt) return 0;
        size_t bs = (size_t)(gt - s) + 1;
        const char *e = mem_find_ci_local(s + bs, n - bs, close, strlen(close));
        if (!e) return 0;
        size_t be = (size_t)(e - s);
        *body = s + bs;
        *blen = be - bs;
        *next = be + strlen(close);
        return 1;
    }
    return 0;
}

/* ---------------- 分词 ---------------- */

typedef struct {
    char t[MAX_TOK][24]; int n;
    char neg[MAX_TOK][40]; int nneg;    /* -排除词 */
    char phrase[160]; int has_phrase;   /* "精确短语" */
} Toks;

static void tok_cb(void *ctx, const char *term, uint32_t len) {
    Toks *t = (Toks *)ctx;
    if (t->n >= MAX_TOK || len == 0 || len >= 24) return;
    if (len == 3 && ((unsigned char)term[0] & 0x80)) return;   /* 单个汉字太散，不做关键词 */
    if (len == 1 && ((unsigned char)term[0] < 0x80)) return;   /* 单个字母同理，否则 "a" 命中一大片 */
    for (int i = 0; i < t->n; i++)
        if (strlen(t->t[i]) == len && !memcmp(t->t[i], term, len)) return;
    memcpy(t->t[t->n], term, len);
    t->t[t->n][len] = 0;
    for (uint32_t i = 0; i < len; i++) t->t[t->n][i] = (char)tolower((unsigned char)t->t[t->n][i]);
    t->n++;
}

static void build_tokens(const char *q, Toks *out) {
    memset(out, 0, sizeof(*out));
    /* 先剥出 "短语" 和 -排除词，剩下的按原样切词 */
    char plain[512];
    size_t pn = 0;
    const char *p = q;
    while (*p && pn + 1 < sizeof(plain)) {
        if (*p == '"') {
            p++;
            size_t k = 0;
            while (*p && *p != '"' && k + 1 < sizeof(out->phrase)) out->phrase[k++] = *p++;
            out->phrase[k] = 0;
            if (*p == '"') p++;
            out->has_phrase = k > 0;
            continue;
        }
        int at_start = (pn == 0 || plain[pn - 1] == ' ');
        if (*p == '-' && at_start && p[1] && p[1] != ' ') {
            p++;
            size_t k = 0;
            char tmp[40];
            while (*p && *p != ' ' && k + 1 < sizeof(tmp)) tmp[k++] = *p++;
            tmp[k] = 0;
            if (k && out->nneg < MAX_TOK) {
                memcpy(out->neg[out->nneg], tmp, k + 1);
                out->nneg++;
            }
            continue;
        }
        plain[pn++] = *p++;
    }
    plain[pn] = 0;
    tokenize_query(plain, pn, tok_cb, out, NULL);
}

/* ASCII 大小写无关的子串查找 */
static int has_ci(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    return mem_find_ci_local(hay, strlen(hay), needle, strlen(needle)) != NULL;
}

/* ---------------- 日期 ---------------- */

static void norm_date(const char *s, char *out, size_t cap) {
    out[0] = 0;
    if (!s || !s[0]) return;
    /* 2026-12-14T... 或 2026-12-14 12:10 */
    for (const char *p = s; *p; p++) {
        if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) &&
            isdigit((unsigned char)p[2]) && isdigit((unsigned char)p[3]) &&
            p[4] == '-' && isdigit((unsigned char)p[5]) && isdigit((unsigned char)p[6]) &&
            p[7] == '-' && isdigit((unsigned char)p[8]) && isdigit((unsigned char)p[9])) {
            cp(out, cap, p, 10);
            return;
        }
    }
    /* Mon, 14 Dec 2026 12:10:00 +0800 */
    static const char *MON[] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    int day = 0; char mon[8] = ""; int year = 0;
    if (sscanf(s, "%*3s, %d %3s %d", &day, mon, &year) == 3 ||
        sscanf(s, "%d %3s %d", &day, mon, &year) == 3) {
        for (int i = 0; i < 12; i++) {
            if (!strncasecmp(mon, MON[i], 3)) {
                snprintf(out, cap, "%04d-%02d-%02d", year, i + 1, day);
                return;
            }
        }
    }
}

/* ---------------- 摘要 ---------------- */

static void make_snippet(const char *text, const Toks *tk, char *out, size_t cap, size_t width) {
    out[0] = 0;
    if (!text || !text[0]) return;
    size_t n = strlen(text);
    const char *hit = NULL;
    for (int i = 0; i < tk->n; i++) {
        const char *p = mem_find_ci_local(text, n, tk->t[i], strlen(tk->t[i]));
        if (p && (!hit || p < hit)) hit = p;
    }
    size_t start = 0;
    if (hit) {
        size_t pos = (size_t)(hit - text);
        start = pos > 40 ? pos - 40 : 0;
        while (start > 0 && ((unsigned char)text[start] & 0xC0) == 0x80) start--;
    }
    size_t end = start + width;
    if (end > n) end = n;
    while (end < n && ((unsigned char)text[end] & 0xC0) == 0x80) end++;
    /* 各站模板尾巴（"#欢迎关注公众号…"）不算正文 */
    static const char *TAIL[] = { "#欢迎关注", "更多精彩内容", "点击阅读原文", "扫码关注", "责任编辑：" };
    size_t o = 0;
    if (start > 0 && o + 3 < cap) {
        o += (size_t)snprintf(out + o, cap - o, "…");
    }
    cp(out + o, cap > o ? cap - o : 1, text + start, end - start);
    for (size_t k = 0; k < sizeof(TAIL) / sizeof(TAIL[0]); k++) {
        char *t = strstr(out, TAIL[k]);
        if (t && t - out >= 12) { *t = 0; break; }
    }
    size_t l = strlen(out);
    if (end < n && l + 3 < cap) strcpy(out + l, "…");
}

/* ---------------- 抓取 ---------------- */

typedef struct {
    int idx;
    const char *name;
    const char *url;      /* 复制一份指针，线程里不再读全局表 */
    char *body;
    size_t len;
    int ok;
    const char *err;
} FeedJob;

static void *feed_thread(void *arg) {
    FeedJob *j = (FeedJob *)arg;
    HttpResponse r;
    memset(&r, 0, sizeof(r));
    if (http_get(j->url, &r, 4000, 4 * 1024 * 1024) == 0 && r.body && r.len) {
        j->body = r.body;
        j->len = r.len;
        j->ok = 1;
    } else {
        if (r.body) free(r.body);
        j->ok = 0;
        j->err = "fetch fail";
    }
    return NULL;
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* 解析一个 feed，往 items 里塞（调用方持有锁） */
static int parse_feed(const char *s, size_t n, int site, Item *items, int *nitems, int cap) {
    int added = 0;
    size_t p = 0;
    while (p < n && *nitems < cap) {
        /* item 或 entry */
        const char *body = NULL;
        size_t blen = 0, next = 0;
        if (!tag_block(s, n, "item", p, &body, &blen, &next)) {
            if (!tag_block(s, n, "entry", p, &body, &blen, &next)) break;
        }
        Item it;
        memset(&it, 0, sizeof(it));
        const char *tb = NULL;
        size_t tl = 0, tn = 0;
        char raw[1500];
        if (tag_block(body, blen, "title", 0, &tb, &tl, &tn)) {
            char t2[600];
            strip_tags(tb, tl, raw, sizeof(raw));
            strip_tags(raw, strlen(raw), t2, sizeof(t2));
            cp(it.title, sizeof(it.title), t2, strlen(t2));
        }
        if (!it.title[0]) { p = next; continue; }

        /* link：RSS 是标签体，Atom 是 href 属性 */
        if (tag_block(body, blen, "link", 0, &tb, &tl, &tn)) {
            char tmp[900];
            strip_tags(tb, tl, tmp, sizeof(tmp));
            if (tmp[0] == 'h') cp(it.url, sizeof(it.url), tmp, strlen(tmp));
        }
        if (!it.url[0]) {
            const char *lh = mem_find_ci_local(body, blen, "href=\"", 6);
            if (lh) {
                const char *b = lh + 6;
                const char *e = memchr(b, '"', (size_t)(body + blen - b));
                if (e) cp(it.url, sizeof(it.url), b, (size_t)(e - b));
            }
        }
        if (!it.url[0]) { p = next; continue; }

        const char *db_ = NULL;
        size_t dl = 0, dn = 0;
        struct { const char *tag; } DT[] = { {"description"}, {"summary"}, {"content"} };
        for (size_t k = 0; k < sizeof(DT) / sizeof(DT[0]); k++) {
            if (tag_block(body, blen, DT[k].tag, 0, &db_, &dl, &dn)) break;
        }
        if (db_) {
            char tmp[2048];
            strip_tags(db_, dl, tmp, sizeof(tmp));
            strip_tags(tmp, strlen(tmp), it.desc, sizeof(it.desc));
        }

        const char *pb = NULL;
        size_t pl = 0, pn = 0;
        struct { const char *tag; } PT[] = { {"pubDate"}, {"published"}, {"updated"}, {"dc:date"} };
        for (size_t k = 0; k < sizeof(PT) / sizeof(PT[0]); k++) {
            if (tag_block(body, blen, PT[k].tag, 0, &pb, &pl, &pn)) break;
        }
        if (pb) {
            char tmp[128];
            strip_tags(pb, pl, tmp, sizeof(tmp));
            norm_date(tmp, it.date, sizeof(it.date));
        }
        it.site = site;
        items[(*nitems)++] = it;
        added++;
        p = next;
    }
    return added;
}

static int cmp_item(const void *a, const void *b) {
    const Item *x = (const Item *)a, *y = (const Item *)b;
    return y->score - x->score;
}

typedef struct { const char *url; char *snippet; const Toks *tk; } FetchJob;

static void *fetch_one(void *arg) {
    FetchJob *j = (FetchJob *)arg;
    HtmlDoc doc;
    memset(&doc, 0, sizeof(doc));
    char final[1024], err[128];
    if (fetch_page(j->url, &doc, final, sizeof(final), err, sizeof(err)) == 0 &&
        doc.text && strlen(doc.text) > 80) {
        char sn[640];
        make_snippet(doc.text, j->tk, sn, sizeof(sn), 160);
        if (sn[0]) j->snippet = xstrdup(sn);
    }
    html_free(&doc);
    return NULL;
}

/* ---------------- 主流程 ---------------- */

int bear_live_search(const char *query, int limit, int fetch_n, BLResult *out) {
    if (!query || !out) return -1;
    memset(out, 0, sizeof(*out));
    feeds_init();
    if (limit <= 0) limit = 10;
    if (limit > 20) limit = 20;
    if (fetch_n < 0) fetch_n = 0;
    if (fetch_n > 6) fetch_n = 6;
    long t0 = now_ms();

    Toks tk;
    build_tokens(query, &tk);
    if (tk.n == 0 && !tk.has_phrase) return 0;   /* 只给了 -排除词 就没得搜了 */

    pthread_mutex_lock(&g_feeds_mu);
    int nf = g_nfeeds;
    Feed feeds[MAX_FEEDS];
    memcpy(feeds, g_feeds, sizeof(Feed) * (size_t)nf);
    pthread_mutex_unlock(&g_feeds_mu);

    FeedJob jobs[MAX_FEEDS];
    pthread_t th[MAX_FEEDS];
    char made[MAX_FEEDS];
    memset(jobs, 0, sizeof(jobs));
    memset(made, 0, sizeof(made));
    for (int i = 0; i < nf; i++) {
        jobs[i].idx = i;
        jobs[i].name = feeds[i].name;
        jobs[i].url = feeds[i].url;
        if (pthread_create(&th[i], NULL, feed_thread, &jobs[i]) == 0) made[i] = 1;
        else jobs[i].ok = 0;      /* 开不出线程就当作这个源失败 */
    }
    for (int i = 0; i < nf; i++) if (made[i]) pthread_join(th[i], NULL);
    long t_feeds = now_ms() - t0;

    Item *items = xmalloc(sizeof(Item) * MAX_ITEMS);
    int nitems = 0, ok = 0;
    for (int i = 0; i < nf; i++) {
        if (!jobs[i].ok) continue;
        ok++;
        parse_feed(jobs[i].body, jobs[i].len, i, items, &nitems, MAX_ITEMS);
        free(jobs[i].body);
        jobs[i].body = NULL;
    }

    /* 打分：标题命中权重最高，正文提到算弱证据，年份新的稍抬 */
    /* 关键词分强弱：纯数字（2026 这类年份）只算弱证据，不然"苹果 2026"会命中一堆无关的年度盘点 */
    char strong[MAX_TOK];
    int nstrong = 0;
    for (int k = 0; k < tk.n; k++) {
        int digits = 1;
        for (const char *p = tk.t[k]; *p; p++) if (!isdigit((unsigned char)*p)) { digits = 0; break; }
        strong[k] = digits ? 0 : 1;
        nstrong += strong[k];
    }
    int need = nstrong <= 2 ? nstrong : 2;   /* 两个词以上时，命中其中两个就算"沾边" */
    if (need < 1) need = 1;

    for (int i = 0; i < nitems; i++) {
        Item *it = &items[i];
        int ht = 0, hw = 0, hd = 0, cov = 0;
        for (int k = 0; k < tk.n; k++) {
            int in_t = has_ci(it->title, tk.t[k]);
            int in_d = !in_t && has_ci(it->desc, tk.t[k]);
            if (in_t) { if (strong[k]) { ht++; cov++; } else hw++; }
            else if (in_d) { hd++; if (strong[k]) cov++; }
        }
        /* -排除词：标题或摘要里出现就整条丢掉 */
        int bad = 0;
        for (int k = 0; k < tk.nneg && !bad; k++)
            if (has_ci(it->title, tk.neg[k]) || has_ci(it->desc, tk.neg[k])) bad = 1;
        if (bad) { it->score = -1; continue; }
        /* "精确短语"：连在一起才算 */
        if (tk.has_phrase && !has_ci(it->title, tk.phrase) && !has_ci(it->desc, tk.phrase)) {
            it->score = -1; continue;
        }
        /* 只有短语、没有普通词（比如只搜 "固态电池"）：命中短语就算 */
        if (tk.n == 0) {
            it->score = (tk.has_phrase && (has_ci(it->title, tk.phrase) || has_ci(it->desc, tk.phrase))) ? 12 : -1;
            if (it->score > 0 && it->date[0] == '2') {
                int y = atoi(it->date);
                if (y > 2020) it->score += (y - 2020) * 6 / 10;
            }
            continue;
        }
        /* 覆盖率不够就当没命中：宁可少给几条，也别把"只沾了一个词"的排上来 */
        if (cov < need) { it->score = -1; continue; }
        /* 词多的查询再加一道：标题里至少得有两个词，否则全是"正文顺带提了一句"的噪声 */
        if (nstrong >= 3 && ht < 2) { it->score = -1; continue; }
        int s = ht * 20 + hw * 3;
        if (nstrong && ht == nstrong) s += 20;
        s += hd < 4 ? hd * 2 : 8;
        if (it->date[0] == '2') {
            int y = atoi(it->date);
            if (y > 2020) s += (y - 2020) * 6 / 10;   /* 新文章稍微抬一点 */
        }
        it->score = s;
    }
    qsort(items, (size_t)nitems, sizeof(Item), cmp_item);

    /* 按 URL 去重，挑前 limit 条 */
    BLResult *r = out;
    r->items = xmalloc(sizeof(BLRItem) * (size_t)limit);
    memset(r->items, 0, sizeof(BLRItem) * (size_t)limit);
    int seen_dup = 0;
    for (int i = 0; i < nitems && r->n < limit; i++) {
        Item *it = &items[i];
        if (it->score < 0) break;
        int dup = 0;
        for (int k = 0; k < r->n; k++) {
            size_t la = strlen(r->items[k].url), lb = strlen(it->url);
            while (la && r->items[k].url[la-1] == '/') la--;
            while (lb && it->url[lb-1] == '/') lb--;
            if (la == lb && !memcmp(r->items[k].url, it->url, la)) { dup = 1; break; }
        }
        if (dup) { seen_dup++; continue; }
        BLRItem *d = &r->items[r->n++];
        cp(d->title, sizeof(d->title), it->title, strlen(it->title));
        cp(d->url, sizeof(d->url), it->url, strlen(it->url));
        cp(d->site, sizeof(d->site), jobs[it->site].name ? jobs[it->site].name : "",
           jobs[it->site].name ? strlen(jobs[it->site].name) : 0);
        cp(d->date, sizeof(d->date), it->date, strlen(it->date));
        make_snippet(it->desc[0] ? it->desc : it->title, &tk, d->snippet, sizeof(d->snippet), 140);
        d->score = it->score;
    }
    /* 命中总数：所有得分 >= 0 的条目（含被 limit 截掉的） */
    int matched = 0;
    for (int i = 0; i < nitems; i++) if (items[i].score >= 0) matched++;
    (void)seen_dup;
    free(items);

    r->matched = matched;
    r->feeds = nf;
    r->feeds_ok = ok;
    r->docs = nitems;
    r->feed_ms = t_feeds;

    /* --fetch N：抓正文换成真摘要（可选）。几条一起并发，不然 3 条就是 3 个 RTT */
    if (fetch_n > 0 && r->n > 0) {
        int m = fetch_n < r->n ? fetch_n : r->n;
        FetchJob *fj = xmalloc(sizeof(FetchJob) * (size_t)m);
        pthread_t *ft = xmalloc(sizeof(pthread_t) * (size_t)m);
        char *fm = xmalloc((size_t)m);
        memset(fm, 0, (size_t)m);


        for (int i = 0; i < m; i++) {
            fj[i].url = r->items[i].url;
            fj[i].snippet = NULL;
            fj[i].tk = &tk;
            if (pthread_create(&ft[i], NULL, fetch_one, &fj[i]) == 0) fm[i] = 1;
        }
        for (int i = 0; i < m; i++) if (fm[i]) pthread_join(ft[i], NULL);
        for (int i = 0; i < m; i++) {
            if (fj[i].snippet) {
                cp(r->items[i].snippet, sizeof(r->items[i].snippet), fj[i].snippet, strlen(fj[i].snippet));
                free(fj[i].snippet);
            }
        }
        free(fj); free(ft); free(fm);
    }

    r->ms = now_ms() - t0;
    return 0;
}

void bear_live_free(BLResult *r) {
    if (!r) return;
    free(r->items);
    r->items = NULL;
    r->n = 0;
}

int bear_live_set_feeds(const char *lines) {
    pthread_mutex_lock(&g_feeds_mu);
    feeds_init();
    if (!lines) {
        g_nfeeds = 6;
        pthread_mutex_unlock(&g_feeds_mu);
        return 0;
    }
    static char store[4096];
    snprintf(store, sizeof(store), "%s", lines);
    int n = 0;
    char *p = store;
    while (p && *p && n < MAX_FEEDS) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char *tab = strchr(p, '\t');
        if (tab) {
            *tab = 0;
            char *nm = g_feed_name[n], *um = g_feed_url[n];
            size_t nlen = strlen(p), ulen = strlen(tab + 1);
            if (nlen >= sizeof(g_feed_name[n])) nlen = sizeof(g_feed_name[n]) - 1;
            memcpy(nm, p, nlen); nm[nlen] = 0;
            if (ulen >= sizeof(g_feed_url[n])) ulen = sizeof(g_feed_url[n]) - 1;
            memcpy(um, tab + 1, ulen); um[ulen] = 0;
            g_feeds[n].name = nm;
            g_feeds[n].url = um;
            n++;
        }
        p = nl ? nl + 1 : NULL;
    }
    g_nfeeds = n;
    pthread_mutex_unlock(&g_feeds_mu);
    return n;
}