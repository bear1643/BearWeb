#include "common.h"
#include "net.h"

/* ================= bearweb rss：把 RSS / Atom 变成种子清单 =================
 * 加新站最麻烦的一步不是抓，而是"找到文章 URL 列表"。
 * 大多数媒体都给 RSS，但 crawl 只认 HTML，直接把 feed 丢进去什么也抓不到。
 * 这个命令把 feed 里的文章链接抽出来写成种子文件，交给 crawl 用。 */

static const char *mem_find_ci(const char *h, size_t hn, const char *nd, size_t nn) {
    if (!nn || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t k = 0;
        while (k < nn && tolower((unsigned char)h[i + k]) == tolower((unsigned char)nd[k])) k++;
        if (k == nn) return h + i;
    }
    return NULL;
}

typedef struct { char **v; int n, cap; } SList;

static void sl_add(SList *s, const char *u, size_t n) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 64;
        s->v = (char **)xrealloc(s->v, sizeof(char *) * (size_t)s->cap);
    }
    char *x = (char *)xmalloc(n + 1);
    memcpy(x, u, n);
    x[n] = 0;
    /* feed 里的 &amp; 要还原成 &：InfoQ 给的是
       "…?utm_source=rss&amp;utm_medium=article"，不解就把 "amp;utm_medium"
       当成参数名，跟踪参数剥不干净。 */
    if (strstr(x, "&amp;")) {
        char *r = x, *w = x;
        while (*r) {
            if (!strncmp(r, "&amp;", 5)) { *w++ = '&'; r += 5; }
            else *w++ = *r++;
        }
        *w = 0;
    }
    s->v[s->n++] = x;
}

static int sl_has(const SList *s, const char *u, size_t n) {
    for (int i = 0; i < s->n; i++) if (strlen(s->v[i]) == n && !memcmp(s->v[i], u, n)) return 1;
    return 0;
}

static void sl_free(SList *s) {
    for (int i = 0; i < s->n; i++) free(s->v[i]);
    free(s->v);
    s->v = NULL;
    s->n = s->cap = 0;
}

/* 从一段 XML 里抽文章链接。两种格式都要能认：
 *   RSS 2.0  <item><link>https://x/y</link></item>
 *   Atom     <entry><link rel="alternate" href="https://x/y"/></entry> */
static void parse_feed(const char *body, size_t len, SList *out) {
    const char *p = body, *end = body + len;
    while (p < end) {
        const char *it = mem_find_ci(p, (size_t)(end - p), "<item", strlen("<item"));
        const char *en = mem_find_ci(p, (size_t)(end - p), "<entry", strlen("<entry"));
        const char *st = NULL;
        int atom = 0;
        if (it && (!en || it < en)) st = it;
        else if (en) { st = en; atom = 1; }
        if (!st) break;
        const char *close1 = mem_find_ci(st, (size_t)(end - st), atom ? "</entry" : "</item",
                                          atom ? strlen("</entry") : strlen("</item"));
        const char *seg_end = close1 ? close1 : end;

        if (!atom) {
            const char *lk = mem_find_ci(st, (size_t)(seg_end - st), "<link", strlen("<link"));
            if (lk) {
                const char *gt = memchr(lk, '>', (size_t)(seg_end - lk));
                if (gt) {
                    const char *u = gt + 1;
                    if (u < seg_end && u[0] == '<') {
                        /* <link> 里可能直接嵌 CDATA 或 <![CDATA[...]]> */
                        const char *cd = mem_find_ci(u, (size_t)(seg_end - u), "<![CDATA[", strlen("<![CDATA["));
                        if (cd && cd == u) u = cd + 9;
                    }
                    const char *ue = u;
                    /* CDATA 结尾的 "]]>" 里第一个 ] 也要停下——原来只认 < " \n 空格，
                       36氪的 <link><![CDATA[url]]></link> 会被整段吃进去，
                       抽出来的 URL 末尾挂着 "]]>"，抓取必然失败 */
                    while (ue < seg_end && *ue != '<' && *ue != '"' && *ue != '\n' && *ue != ' ' && *ue != ']') ue++;
                    if (ue > u && (size_t)(ue - u) > 8) sl_add(out, u, (size_t)(ue - u));
                }
            }
        } else {
            /* Atom：找 rel="alternate" 的 href，没有就取第一个 href */
            const char *lk = st;
            for (;;) {
                lk = mem_find_ci(lk, (size_t)(seg_end - lk), "<link", strlen("<link"));
                if (!lk) break;
                const char *tag_end = memchr(lk, '>', (size_t)(seg_end - lk));
                if (!tag_end) break;
                const char *hf = mem_find_ci(lk, (size_t)(tag_end - lk), "href=\"", strlen("href=\""));
                if (hf) {
                    const char *u = hf + 6;
                    const char *ue = memchr(u, '"', (size_t)(tag_end - u));
                    if (ue && (size_t)(ue - u) > 8) {
                        sl_add(out, u, (size_t)(ue - u));
                        break;
                    }
                }
                lk = tag_end;
            }
        }
        p = seg_end;
    }
}

int cmd_rss(char **urls, int nurls, const char *outfile, int max_per) {
    SList all = {0};
    int ok_feed = 0;
    for (int i = 0; i < nurls; i++) {
        HttpResponse r;
        memset(&r, 0, sizeof(r));
        if (http_get(urls[i], &r, 20000, 8u << 20) != 0 || !r.ok || !r.body) {
            fprintf(stderr, "!! %s 取不到\n", urls[i]);
            http_free(&r);
            continue;
        }
        Buf un;
        buf_init(&un);
        if (r.len > 2 && (unsigned char)r.body[0] == 0x1f && (unsigned char)r.body[1] == 0x8b) {
            if (gz_inflate(r.body, r.len, &un) == 0 && un.len) {
                free(r.body);
                r.body = (char *)un.p;
                r.len = un.len;
                r.body[r.len] = 0;
            } else buf_free(&un);
        }
        SList one = {0};
        parse_feed(r.body, r.len, &one);
        int kept = 0;
        for (int k = 0; k < one.n && kept < max_per; k++) {
            const char *u = one.v[k];
            size_t ul = strlen(u);
            if (ul < 12 || strncmp(u, "http", 4)) continue;
            if (sl_has(&all, u, ul)) continue;
            sl_add(&all, u, ul);
            kept++;
        }
        fprintf(stderr, "%-58s %d 条%s\n", urls[i], one.n, kept < one.n ? "（截断）" : "");
        if (one.n) ok_feed++;
        sl_free(&one);
        http_free(&r);
    }
    FILE *f = outfile && strcmp(outfile, "-") ? fopen(outfile, "w") : stdout;
    if (!f) { fprintf(stderr, "bearweb: 写不了 %s\n", outfile); sl_free(&all); return 1; }
    for (int i = 0; i < all.n; i++) fprintf(f, "%s\n", all.v[i]);
    if (f != stdout) fclose(f);
    fprintf(stderr, "共 %d 个 feed 有内容，抽出 %d 条唯一链接\n", ok_feed, all.n);
    sl_free(&all);
    return all.n ? 0 : 1;
}
/* ---------- bearweb sync：按 RSS 增量更新 ----------
 * sitemap 只覆盖一部分站，RSS 覆盖另一部分（OpenAI、HuggingFace、TechCrunch 这类
 * 都只给 feed）。把两者分开：update 管 sitemap，sync 管 feed，都是喂同一套 crawl。 */
typedef struct { char *url; uint32_t date; } SyncEnt;

static uint32_t feed_date_of(const char *seg, const char *seg_end) {
    static const char *KEYS[] = { "<pubDate", "<published", "<updated", "<dc:date" };
    for (size_t k = 0; k < sizeof(KEYS) / sizeof(KEYS[0]); k++) {
        const char *p = mem_find_ci(seg, (size_t)(seg_end - seg), KEYS[k], strlen(KEYS[k]));
        if (!p) continue;
        const char *gt = memchr(p, '>', (size_t)(seg_end - p));
        if (!gt) continue;
        const char *v = gt + 1;
        /* RFC822: "Tue, 10 Dec 2026 08:00:00 +0000" / ISO: "2026-12-10T08:00:00Z" */
        int y = 0, m = 0, d = 0;
        if (sscanf(v, "%d-%d-%d", &y, &m, &d) != 3) {
            static const char *MON[] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
            char mon[8] = {0};
            int dd = 0, yy = 0;
            const char *comma = memchr(v, ',', (size_t)(seg_end - v));
            const char *base = comma ? comma + 1 : v;
            if (sscanf(base, " %d %3s %d", &dd, mon, &yy) == 3) {
                for (int i = 0; i < 12; i++)
                    if (!strncasecmp(mon, MON[i], 3)) { m = i + 1; break; }
                d = dd; y = yy;
            }
        }
        if (y >= 1990 && y <= 2100 && m >= 1 && m <= 12 && d >= 1 && d <= 31)
            return (uint32_t)(y * 10000 + m * 100 + d);
    }
    return 0;
}

static uint32_t sync_cutoff(int days) {
    time_t t = time(NULL) - (time_t)days * 86400;
    struct tm tm;
    localtime_r(&t, &tm);
    return (uint32_t)((tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday);
}

static int sync_has(SyncEnt *v, int n, const char *u) {
    for (int i = 0; i < n; i++) if (!strcmp(v[i].url, u)) return 1;
    return 0;
}

/* 抽一个 feed 的 (url, date) 列表 */
static int sync_parse(const char *body, size_t len, SyncEnt *out, int cap) {
    int n = 0;
    const char *p = body, *end = body + len;
    while (p < end && n < cap) {
        const char *it = mem_find_ci(p, (size_t)(end - p), "<item", strlen("<item"));
        const char *en = mem_find_ci(p, (size_t)(end - p), "<entry", strlen("<entry"));
        const char *st = NULL;
        int atom = 0;
        if (it && (!en || it < en)) st = it;
        else if (en) { st = en; atom = 1; }
        if (!st) break;
        const char *close1 = mem_find_ci(st, (size_t)(end - st), atom ? "</entry" : "</item",
                                          atom ? strlen("</entry") : strlen("</item"));
        const char *seg_end = close1 ? close1 : end;
        char url[1200] = {0};
        if (!atom) {
            const char *lk = mem_find_ci(st, (size_t)(seg_end - st), "<link", strlen("<link"));
            if (lk) {
                const char *gt = memchr(lk, '>', (size_t)(seg_end - lk));
                if (gt) {
                    const char *u = gt + 1;
                    const char *cd = mem_find_ci(u, (size_t)(seg_end - u), "<![CDATA[", strlen("<![CDATA["));
                    if (cd && cd == u) u = cd + 9;
                    size_t k = 0;
                    while (u + k < seg_end && u[k] != '<' && u[k] != '"' && u[k] != '\n' && u[k] != ' ' && k < sizeof(url) - 1) {
                        url[k] = u[k]; k++;
                    }
                    url[k] = 0;
                }
            }
        } else {
            const char *lk = st;
            for (;;) {
                lk = mem_find_ci(lk, (size_t)(seg_end - lk), "<link", strlen("<link"));
                if (!lk) break;
                const char *tag_end = memchr(lk, '>', (size_t)(seg_end - lk));
                if (!tag_end) break;
                const char *hf = mem_find_ci(lk, (size_t)(tag_end - lk), "href=\"", strlen("href=\""));
                if (hf) {
                    const char *u = hf + 6;
                    const char *ue = memchr(u, '"', (size_t)(tag_end - u));
                    if (ue && (size_t)(ue - u) < sizeof(url)) {
                        memcpy(url, u, (size_t)(ue - u));
                        url[ue - u] = 0;
                        break;
                    }
                }
                lk = tag_end;
            }
        }
        if (strlen(url) > 12 && !strncmp(url, "http", 4)) {
            out[n].url = xstrdup(url);
            out[n].date = feed_date_of(st, seg_end);
            n++;
        }
        p = seg_end;
    }
    return n;
}

int cmd_sync(const char *dbdir, const char *feedsfile, int max_pages, int days,
             int threads, int delay_ms) {
    if (max_pages <= 0) max_pages = 400;
    if (days <= 0) days = 45;
    if (threads <= 0) threads = 4;
    if (delay_ms < 0) delay_ms = 150;
    FILE *ff = fopen(feedsfile, "r");
    if (!ff) { fprintf(stderr, "bearweb: 打不开 feed 清单 %s\n", feedsfile); return 1; }
    char line[2048];
    int nfeeds = 0, okfeed = 0;
    SyncEnt *ents = NULL;
    int nents = 0, cap = 0;
    uint32_t cutoff = sync_cutoff(days);
    fprintf(stderr, "只看 %u 之后发布的条目（--days %d）\n", cutoff, days);

    while (fgets(line, sizeof(line), ff)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t ln = strlen(s);
        while (ln && (s[ln-1] == '\n' || s[ln-1] == '\r' || s[ln-1] == ' ')) s[--ln] = 0;
        if (ln < 10 || s[0] != 'h') continue;
        nfeeds++;
        HttpResponse r;
        memset(&r, 0, sizeof(r));
        if (http_get(s, &r, 20000, 8u << 20) != 0 || !r.ok || !r.body) {
            fprintf(stderr, "!! %s 取不到\n", s);
            http_free(&r);
            continue;
        }
        Buf un;
        buf_init(&un);
        if (r.len > 2 && (unsigned char)r.body[0] == 0x1f && (unsigned char)r.body[1] == 0x8b) {
            if (gz_inflate(r.body, r.len, &un) == 0 && un.len) {
                free(r.body);
                r.body = (char *)un.p;
                r.len = un.len;
                r.body[r.len] = 0;
            } else buf_free(&un);
        }
        SyncEnt tmp[512];
        int nt = sync_parse(r.body, r.len, tmp, 512);
        int kept = 0;
        for (int i = 0; i < nt; i++) {
            if (tmp[i].date && tmp[i].date < cutoff) { free(tmp[i].url); continue; }
            if (sync_has(ents, nents, tmp[i].url)) { free(tmp[i].url); continue; }
            if (nents == cap) { cap = cap ? cap * 2 : 512; ents = (SyncEnt *)xrealloc(ents, sizeof(SyncEnt) * (size_t)cap); }
            ents[nents++] = tmp[i];
            kept++;
        }
        fprintf(stderr, "%-56s %3d 条 / 新的 %3d\n", s, nt, kept);
        if (nt) okfeed++;
        http_free(&r);
    }
    fclose(ff);

    if (!nents) {
        printf("没有新条目（%d 个 feed，%d 个可用）\n", nfeeds, okfeed);
        return 0;
    }
    /* 新的排前面：feed 一般也按时间倒序，这里再按日期稳一次 */
    for (int i = 1; i < nents; i++) {
        SyncEnt t = ents[i];
        int k = i - 1;
        while (k >= 0 && ents[k].date < t.date) { ents[k + 1] = ents[k]; k--; }
        ents[k + 1] = t;
    }
    int take = nents < max_pages ? nents : max_pages;
    char sp[1300];
    snprintf(sp, sizeof(sp), "%s/seeds-sync.txt", dbdir);
    FILE *sf = fopen(sp, "w");
    if (!sf) {
        fprintf(stderr, "bearweb: 写不了 %s\n", sp);
        for (int i = 0; i < nents; i++) free(ents[i].url);
        free(ents);
        return 1;
    }
    for (int i = 0; i < take; i++) fprintf(sf, "%s\n", ents[i].url);
    fclose(sf);
    printf("%d 个 feed 可用，发现 %d 条新链接，本轮抓 %d 条\n", okfeed, nents, take);

    char **seeds = (char **)xmalloc(sizeof(char *) * (size_t)take);
    for (int i = 0; i < take; i++) seeds[i] = ents[i].url;
    int rc = cmd_crawl(dbdir, seeds, take, take, 0, threads, (double)delay_ms, 0);
    for (int i = 0; i < nents; i++) free(ents[i].url);
    free(ents);
    free(seeds);
    return rc;
}
