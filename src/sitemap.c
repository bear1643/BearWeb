/* bearweb sitemap —— 按 <lastmod> 从一个 sitemap（index）里挑出"最近的文章 URL"
 *
 * 替代原来的 sitemap_recent.py：这一步只做"发请求 + 扫 XML + 排序"，没有 Python 特有的
 * 依赖，放到 C 里之后运行端就彻底不需要解释器了。
 *
 *   bearweb sitemap -o seeds.txt --since 2024 --max 5000 https://www.ifanr.com/sitemap.xml
 */
#include "common.h"
#include "net.h"

#define SM_MAX 200000

typedef struct { char url[600]; char mod[24]; } Entry;

typedef struct {
    Entry *e;
    int n, cap;
} Entries;

static void ent_add(Entries *v, const char *url, size_t ul, const char *mod, size_t ml) {
    if (!ul || v->n >= SM_MAX) return;
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 4096;
        v->e = xrealloc(v->e, sizeof(Entry) * (size_t)v->cap);
    }
    if (ul >= sizeof(v->e[0].url)) ul = sizeof(v->e[0].url) - 1;
    memcpy(v->e[v->n].url, url, ul);
    v->e[v->n].url[ul] = 0;
    if (ml >= sizeof(v->e[0].mod)) ml = sizeof(v->e[0].mod) - 1;
    memcpy(v->e[v->n].mod, mod, ml);
    v->e[v->n].mod[ml] = 0;
    v->n++;
}

static const char *find_ci(const char *h, size_t hn, const char *nd, size_t nn) {
    if (!nn || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++)
        if (!strncasecmp(h + i, nd, nn)) return h + i;
    return NULL;
}

/* 取 <tag>...</tag> 的内容 */
static int tag_text(const char *s, size_t n, const char *tag, const char **out, size_t *outlen) {
    char op[48], cl[48];
    snprintf(op, sizeof(op), "<%s", tag);
    snprintf(cl, sizeof(cl), "</%s>", tag);
    const char *p = find_ci(s, n, op, strlen(op));
    if (!p) return 0;
    const char *gt = memchr(p, '>', (size_t)(s + n - p));
    if (!gt) return 0;
    const char *b = gt + 1;
    const char *e = find_ci(b, (size_t)(s + n - b), cl, strlen(cl));
    if (!e) return 0;
    *out = b;
    *outlen = (size_t)(e - b);
    return 1;
}

static char *fetch_sitemap(const char *url, size_t *outlen) {
    HttpResponse r;
    memset(&r, 0, sizeof(r));
    if (http_get(url, &r, 20000, 64 * 1024 * 1024) != 0 || !r.body) return NULL;
    if (r.len >= 2 && (unsigned char)r.body[0] == 0x1f && (unsigned char)r.body[1] == 0x8b) {
        Buf b;
        buf_init(&b);
        if (gz_inflate(r.body, r.len, &b) != 0) { buf_free(&b); http_free(&r); return NULL; }
        http_free(&r);
        *outlen = b.len;
        return (char *)b.p;      /* 调用方 free */
    }
    *outlen = r.len;
    return r.body;               /* http_free 里就是 free，这里直接把所有权交出去 */
}

/* 递归展开 sitemapindex */
static void load_sitemap(const char *url, int depth, Entries *out, int verbose) {
    size_t n = 0;
    char *xml = fetch_sitemap(url, &n);
    if (!xml) { if (verbose) fprintf(stderr, "  ! %s 拉取失败\n", url); return; }
    int is_index = find_ci(xml, n, "<sitemapindex", strlen("<sitemapindex")) != NULL;

    if (is_index && depth > 0) {
        size_t p = 0;
        int subs = 0;
        while (p < n) {
            const char *loc = NULL;
            size_t ll = 0;
            if (!tag_text(xml + p, n - p, "loc", &loc, &ll)) break;
            char u[600];
            size_t c = ll < sizeof(u) - 1 ? ll : sizeof(u) - 1;
            memcpy(u, loc, c);
            u[c] = 0;
            /* 用户归档/分类法/作者的子 sitemap 不是文章，跳过 */
            static const char *SKIP[] = { "users-", "taxonomies", "/author", "sitemap-users" };
            int skip = 0;
            for (size_t k = 0; k < sizeof(SKIP) / sizeof(SKIP[0]); k++)
                if (strstr(u, SKIP[k])) { skip = 1; break; }
            if (!skip && strstr(u, "://")) {
                load_sitemap(u, depth - 1, out, verbose);
                subs++;
            }
            p = (size_t)(loc - xml) + ll;
        }
        if (verbose) fprintf(stderr, "  索引 %s → %d 个子 sitemap\n", url, subs);
        free(xml);
        return;
    }

    /* 普通 sitemap：<url><loc>..</loc><lastmod>..</lastmod></url> */
    size_t p = 0;
    int got = 0;
    while (p < n) {
        const char *loc = NULL;
        size_t ll = 0;
        if (!tag_text(xml + p, n - p, "loc", &loc, &ll)) break;
        const char *mod = NULL;
        size_t ml = 0;
        size_t after = (size_t)(loc - xml) + ll;
        size_t lim = n - after < 4096 ? n - after : 4096;
        if (!tag_text(xml + after, lim, "lastmod", &mod, &ml)) { mod = ""; ml = 0; }
        ent_add(out, loc, ll, mod, ml);
        got++;
        p = after;
    }
    if (verbose) fprintf(stderr, "  %s → %d 条 URL\n", url, got);
    free(xml);
}

static int cmp_new_first(const void *a, const void *b) {
    const Entry *x = (const Entry *)a, *y = (const Entry *)b;
    return strcmp(y->mod, x->mod);      /* YYYY-MM-DD 字符串倒序即时间倒序 */
}

int cmd_sitemap(const char *index_url, const char *outfile, int since, int maxn, int depth) {
    if (!index_url) return 1;
    Entries v;
    memset(&v, 0, sizeof(v));
    fprintf(stderr, "读 %s（depth=%d）\n", index_url, depth);
    load_sitemap(index_url, depth, &v, 1);
    if (!v.n) { fprintf(stderr, "没拿到任何 URL\n"); free(v.e); return 1; }

    qsort(v.e, (size_t)v.n, sizeof(Entry), cmp_new_first);

    char sincebuf[16];
    snprintf(sincebuf, sizeof(sincebuf), "%04d", since);
    FILE *f = stdout;
    if (outfile && strcmp(outfile, "-")) {
        f = fopen(outfile, "wb");
        if (!f) { fprintf(stderr, "写不了 %s\n", outfile); free(v.e); return 1; }
    }
    int kept = 0, no_date = 0;
    for (int i = 0; i < v.n && kept < maxn; i++) {
        if (!v.e[i].mod[0]) { no_date++; continue; }
        if (strncmp(v.e[i].mod, sincebuf, 4) < 0) break;   /* 已经排序，后面只会更旧 */
        fprintf(f, "%s\n", v.e[i].url);
        kept++;
    }
    if (f != stdout) fclose(f);
    fprintf(stderr, "共 %d 条 URL，输出 %d 条（lastmod >= %s，无日期跳过 %d 条）\n",
            v.n, kept, sincebuf, no_date);
    free(v.e);
    return 0;
}