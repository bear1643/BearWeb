#include "net.h"
#ifndef __ANDROID__
#include <iconv.h>
#endif

static const char *find_ci(const char *h, size_t n, const char *needle) {
    size_t nn = strlen(needle);
    if (!nn || n < nn) return NULL;
    for (size_t i = 0; i + nn <= n; i++) {
        size_t k = 0;
        while (k < nn) {
            unsigned char a = (unsigned char)h[i + k], b = (unsigned char)needle[k];
            if (a < 0x80) a = (unsigned char)tolower(a);
            if (b < 0x80) b = (unsigned char)tolower(b);
            if (a != b) break;
            k++;
        }
        if (k == nn) return h + i;
    }
    return NULL;
}

static void decode_entities(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (*r == '&') {
            char *semi = strchr(r, ';');
            if (semi && semi - r <= 10) {
                char ent[12];
                size_t n = (size_t)(semi - r - 1);
                memcpy(ent, r + 1, n);
                ent[n] = 0;
                const char *rep = NULL;
                char nb[8] = {0};
                if (!strcmp(ent, "amp")) rep = "&";
                else if (!strcmp(ent, "lt")) rep = "<";
                else if (!strcmp(ent, "gt")) rep = ">";
                else if (!strcmp(ent, "quot")) rep = "\"";
                else if (!strcmp(ent, "apos")) rep = "'";
                else if (!strcmp(ent, "nbsp")) rep = " ";
                else if (!strcmp(ent, "mdash")) rep = "—";
                else if (!strcmp(ent, "emsp") || !strcmp(ent, "ensp") ||
                         !strcmp(ent, "thinsp") || !strcmp(ent, "zwnj") ||
                         !strcmp(ent, "zwj") || !strcmp(ent, "shy")) rep = "";
                else if (!strcmp(ent, "middot")) rep = "·";
                else if (!strcmp(ent, "hellip")) rep = "…";
                else if (!strcmp(ent, "ndash")) rep = "–";
                else if (!strcmp(ent, "ldquo")) rep = "“";
                else if (!strcmp(ent, "rdquo")) rep = "”";
                else if (!strcmp(ent, "ndash")) rep = "–";
                else if (!strcmp(ent, "hellip")) rep = "…";
                else if (!strcmp(ent, "ldquo")) rep = "“";
                else if (!strcmp(ent, "rdquo")) rep = "”";
                else if (!strcmp(ent, "middot")) rep = "·";
                else if (ent[0] == '#') {
                    long cp = (ent[1] == 'x' || ent[1] == 'X') ? strtol(ent + 2, NULL, 16) : strtol(ent + 1, NULL, 10);
                    if (cp > 0 && cp < 0x110000) {
                        if (cp < 0x80) { nb[0] = (char)cp; nb[1] = 0; }
                        else if (cp < 0x800) { nb[0] = (char)(0xC0 | (cp >> 6)); nb[1] = (char)(0x80 | (cp & 0x3F)); nb[2] = 0; }
                        else if (cp < 0x10000) { nb[0] = (char)(0xE0 | (cp >> 12)); nb[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); nb[2] = (char)(0x80 | (cp & 0x3F)); nb[3] = 0; }
                        else { nb[0] = (char)(0xF0 | (cp >> 18)); nb[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); nb[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); nb[3] = (char)(0x80 | (cp & 0x3F)); nb[4] = 0; }
                        rep = nb;
                    }
                }
                if (rep) {
                    size_t rl = strlen(rep);
                    memcpy(w, rep, rl);
                    w += rl;
                    r = semi + 1;
                    continue;
                }
            }
        }
        *w++ = *r++;
    }
    *w = 0;
}

static char *to_utf8(const char *s, size_t n, const char *charset, size_t *outlen) {
    if (!charset[0] || !strcasecmp(charset, "utf-8") || !strcasecmp(charset, "utf8")) {
        char *o = xmalloc(n + 1);
        memcpy(o, s, n);
        o[n] = 0;
        *outlen = n;
        return o;
    }
#ifdef __ANDROID__
    /* bionic 不提供 iconv：非 UTF-8 编码按原样返回（与 iconv 不可用时的兜底一致）。
       Android 版暂不做 GB18030/GBK 转码，非 UTF-8 页面可能乱码。 */
    char *o = xmalloc(n + 1);
    memcpy(o, s, n);
    o[n] = 0;
    *outlen = n;
    return o;
#else
    const char *cs = charset;
    if (!strcasecmp(charset, "gb2312") || !strcasecmp(charset, "gbk")) cs = "GB18030";
    iconv_t cd = iconv_open("UTF-8", cs);
    if (cd == (iconv_t)-1) {
        char *o = xmalloc(n + 1);
        memcpy(o, s, n);
        o[n] = 0;
        *outlen = n;
        return o;
    }
    size_t cap = n * 2 + 32;
    char *o = xmalloc(cap);
    char *in = (char *)s, *out = o;
    size_t inleft = n, outleft = cap - 1;
    iconv(cd, &in, &inleft, &out, &outleft);
    iconv_close(cd);
    *out = 0;
    *outlen = (size_t)(out - o);
    return o;
#endif
}

static void meta_charset(const char *html, size_t n, char *out, size_t outsz) {
    out[0] = 0;
    const char *p = find_ci(html, n, "charset=");
    if (p) {
        p += 8;
        while (*p == '"' || *p == '\'') p++;
        size_t i = 0;
        while (p[i] && p + i < html + n && p[i] != '"' && p[i] != '\'' && p[i] != '>' && p[i] != ' ' && p[i] != '/' && i + 1 < outsz) {
            out[i] = (char)tolower((unsigned char)p[i]);
            i++;
        }
        out[i] = 0;
    }
}

int html_parse(const char *raw, size_t n, const char *base_url, const char *ctype, HtmlDoc *out) {
    memset(out, 0, sizeof(*out));
    char cs[32];
    meta_charset(ctype, strlen(ctype), cs, sizeof(cs));
    if (!cs[0]) meta_charset(raw, n, cs, sizeof(cs));
    size_t ulen = 0;
    char *html = to_utf8(raw, n, cs, &ulen);

    /* title */
    const char *t0 = find_ci(html, ulen, "<title");
    if (t0) {
        const char *t1 = strchr(t0, '>');
        const char *t2 = t1 ? find_ci(t1 + 1, ulen - (size_t)(t1 + 1 - html), "</title") : NULL;
        if (t1 && t2) {
            size_t tl = (size_t)(t2 - t1 - 1);
            char *t = xmalloc(tl + 1);
            memcpy(t, t1 + 1, tl);
            t[tl] = 0;
            decode_entities(t);
            /* collapse */
            char *w = t;
            int sp = 0;
            for (char *r = t; *r; r++) {
                if (*r == '\n' || *r == '\r' || *r == '\t' || *r == ' ') { if (sp) continue; sp = 1; *w++ = ' '; }
                else { sp = 0; *w++ = *r; }
            }
            *w = 0;
            utf8_clean(t);
            size_t keep = strlen(t);
            if (keep > 240) { keep = 240; while (keep && ((unsigned char)t[keep] & 0xC0) == 0x80) keep--; t[keep] = 0; }
            out->title = xstrdup(t);
            free(t);
        }
    }
    if (!out->title) out->title = xstrdup("");

    /* text */
    Buf txt;
    buf_init(&txt);
    size_t i = 0;
    while (i < ulen) {
        if (ulen - i > 7 && !strncasecmp(html + i, "<script", 7)) {
            const char *e = find_ci(html + i, ulen - i, "</script");
            if (!e) break;
            i = (size_t)(e - html) + 9;
            continue;
        }
        if (ulen - i > 6 && !strncasecmp(html + i, "<title", 6)) {
            const char *e = find_ci(html + i, ulen - i, "</title");
            if (!e) break;
            i = (size_t)(e - html) + 8;
            continue;
        }
        if (ulen - i > 6 && !strncasecmp(html + i, "<style", 6)) {
            const char *e = find_ci(html + i, ulen - i, "</style");
            if (!e) break;
            i = (size_t)(e - html) + 8;
            continue;
        }
        if (ulen - i > 4 && !memcmp(html + i, "<!--", 4)) {
            const char *e = strstr(html + i, "-->");
            if (!e) break;
            i = (size_t)(e - html) + 3;
            continue;
        }
        if (html[i] == '<') {
            const char *e = memchr(html + i, '>', ulen - i);
            if (!e) break;
            size_t tl = (size_t)(e - (html + i));
            int block = 0;
            if (tl > 1) {
                char tag[16];
                size_t k = 1;
                while (k < tl && k < sizeof(tag) - 1 && html[i + k] != ' ' && html[i + k] != '/' && html[i + k] != '\n') {
                    tag[k - 1] = (char)tolower((unsigned char)html[i + k]);
                    k++;
                }
                tag[k - 1] = 0;
                if (!strcmp(tag, "p") || !strcmp(tag, "div") || !strcmp(tag, "br") || !strcmp(tag, "li") ||
                    !strcmp(tag, "tr") || !strcmp(tag, "h1") || !strcmp(tag, "h2") || !strcmp(tag, "h3") ||
                    !strcmp(tag, "h4") || !strcmp(tag, "h5") || !strcmp(tag, "h6") || !strcmp(tag, "section") ||
                    !strcmp(tag, "article") || !strcmp(tag, "td"))
                    block = 1;
            }
            buf_byte(&txt, block ? '\n' : ' ');
            i = (size_t)(e - html) + 1;
            continue;
        }
        if (html[i] == '\n' || html[i] == '\r' || html[i] == '\t') { buf_byte(&txt, ' '); i++; continue; }
        buf_byte(&txt, (uint8_t)html[i]);
        i++;
    }
    buf_byte(&txt, 0);
    txt.len--;

    decode_entities((char *)txt.p);
    /* 实体就地解码后串长变短，按 NUL 重算长度，避免后续折叠扫到 Buf 尾部未覆盖的残留字节 */
    txt.len = strlen((char *)txt.p);
    utf8_clean((char *)txt.p);
    txt.len = strlen((char *)txt.p);
    /* collapse spaces */
    size_t w = 0;
    int sp = 0;
    for (size_t k = 0; k < txt.len; k++) {
        unsigned char c = txt.p[k];
        if (c == ' ' || c == '\n') {
            if (sp) continue;
            sp = 1;
            txt.p[w++] = '\n';
        } else { sp = 0; txt.p[w++] = c; }
    }
    txt.len = w;
    out->text = (char *)txt.p;
    out->textlen = txt.len;
    (void)base_url;
    free(html);
    return 0;
}

void html_free(HtmlDoc *d) {
    free(d->title);
    free(d->text);
    d->title = NULL;
    d->text = NULL;
    d->textlen = 0;
}

int fetch_page(const char *url, HtmlDoc *doc, char *out_url, size_t outsz, char *err, size_t errlen) {
    HttpResponse r;
    if (http_get(url, &r, 12000, 3u << 20) != 0) {
        if (err) snprintf(err, errlen, "http failed (%d)", r.status);
        http_free(&r);
        return -1;
    }
    if (!strcasestr(r.ctype, "html") && !strcasestr(r.ctype, "text")) {
        if (err) snprintf(err, errlen, "skip type %s", r.ctype);
        http_free(&r);
        return -1;
    }
    if (html_parse(r.body, r.len, url, r.ctype, doc) != 0) {
        if (err) snprintf(err, errlen, "parse failed");
        http_free(&r);
        return -1;
    }
    snprintf(out_url, outsz, "%s", url);
    http_free(&r);
    return 0;
}

/* extract <a href="..."> links, resolve against base, call cb */
/* 取 </a> 之前的内联文本，去标签、折叠空白 */
static void anchor_text_of(const char *p, const char *limit, char *out, size_t outsz) {
    size_t o = 0;
    int sp = 1;
    for (const char *r = p; r < limit && o + 4 < outsz; r++) {
        if (*r == '<') {
            const char *e = memchr(r, '>', (size_t)(limit - r));
            if (!e) break;
            r = e;
            continue;
        }
        unsigned char ch = (unsigned char)*r;
        if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ') { if (sp) continue; sp = 1; out[o++] = ' '; }
        else if (ch >= 0x20) { sp = 0; out[o++] = (char)ch; }
    }
    while (o && out[o-1] == ' ') o--;
    out[o] = 0;
    if (o) decode_entities(out);
}

int html_links(const char *raw, size_t n, const char *base_url, const char *ctype,
               void (*cb)(void *ctx, const char *url, const char *anchor), void *ctx) {
    char cs[32];
    meta_charset(ctype, strlen(ctype), cs, sizeof(cs));
    if (!cs[0]) meta_charset(raw, n, cs, sizeof(cs));
    size_t ulen = 0;
    char *html = to_utf8(raw, n, cs, &ulen);
    size_t i = 0;
    int count = 0;
    while (i + 2 < ulen) {
        const char *a = find_ci(html + i, ulen - i, "<a ");
        if (!a) break;
        const char *tag_end = memchr(a, '>', ulen - (size_t)(a - html));
        if (!tag_end) break;
        const char *h = find_ci(a, (size_t)(tag_end - a) + 1, "href=");
        if (h && h < tag_end) {
            h += 5;
            char q = 0;
            if (*h == '"' || *h == '\'') { q = *h++; }
            const char *e = h;
            if (q) {
                while (e < tag_end && *e != q) e++;
            } else {
                while (e < tag_end && *e != ' ' && *e != '>') e++;
            }
            size_t hl = (size_t)(e - h);
            if (hl > 0 && hl < 1024) {
                char href[1100];
                memcpy(href, h, hl);
                href[hl] = 0;
                char *abs = url_resolve(base_url, href);
                char anchor[160] = "";
                const char *aend = find_ci(tag_end + 1, ulen - (size_t)(tag_end + 1 - html), "</a");
                if (aend) anchor_text_of(tag_end + 1, aend, anchor, sizeof(anchor));
                if (abs) {
                    cb(ctx, abs, anchor);
                    free(abs);
                    count++;
                }
            }
        }
        i = (size_t)(tag_end - html) + 1;
    }
    free(html);
    return count;
}

/* ---------- 发布时间抽取 ---------- */
/* 从 meta / JSON-LD / 正文首屏 / URL 里找 YYYY-MM-DD，返回 yyyymmdd；
   找不到返回 0。宁可缺失也不瞎猜，所以年份只接受 2000..2100。 */
static int date_ok(int y, int m, int d) {
    static const int mday[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (y < 2000 || y > 2100) return 0;
    if (m < 1 || m > 12 || d < 1) return 0;
    int last = mday[m - 1];
    if (m == 2 && ((y % 400 == 0) || (y % 4 == 0 && y % 100 != 0))) last = 29;
    if (d > last) return 0;
    return y * 10000 + m * 100 + d;
}

static uint32_t date_from_text(const char *p, const char *end) {
    while (p < end) {
        if (isdigit((unsigned char)*p)) {
            int y = 0, m = 0, d = 0, k = 0;
            const char *q = p;
            while (q < end && isdigit((unsigned char)*q) && k < 4) { y = y * 10 + (*q - '0'); q++; k++; }
            if (k == 4 && q < end && (*q == '-' || *q == '/' || *q == '.' || *q == '\xe5')) {
                /* 支持 2026-12-13、2026/12/13、2026年12月13日 */
                if ((unsigned char)*q == 0xe5) {
                    if (q + 2 < end) q += 3; else return 0;
                } else q++;
                int k2 = 0;
                while (q < end && isdigit((unsigned char)*q) && k2 < 2) { m = m * 10 + (*q - '0'); q++; k2++; }
                if (k2 >= 1) {
                    if (q < end && (*q == '-' || *q == '/' || *q == '.')) q++;
                    else if (q < end && (unsigned char)*q == 0xe6 && q + 2 < end) q += 3;
                    int k3 = 0;
                    while (q < end && isdigit((unsigned char)*q) && k3 < 2) { d = d * 10 + (*q - '0'); q++; k3++; }
                    int v = date_ok(y, m, d);
                    if (v) return (uint32_t)v;
                }
            }
            p = p + 1;
        } else p++;
    }
    return 0;
}

uint32_t html_date(const char *raw, size_t n, const char *url) {
    static const char *keys[] = {
        "article:published_time", "datePublished", "publishdate", "pubdate",
        "PubDate", "og:release_date", "article:modified_time", "dc.date",
        "date", "time"
    };
    size_t cap = n < 262144 ? n : 262144; /* meta 都在头部 */
    /* 第一遍在头部（256KB）找。InfoQ 的页面头 265KB 全是 CSS/JS 和内联数据，
       日期 <ul class="read-time"><li>2026-12-16 落在 265,339 字节处——正好被截掉，
       93 篇 InfoQ 全没日期。没找到就再扫一遍全文，且只认明确的键，不乱捡正文里的日期。 */
    for (int pass = 0; pass < 2; pass++) {
      static const char *keys2[] = {
        "read-time", "article:published_time", "datePublished", "publishdate",
        "pubdate", "og:release_date", "article:modified_time", "dc.date"
      };
      const char **kp = pass ? keys2 : keys;
      size_t kn = pass ? sizeof(keys2) / sizeof(keys2[0]) : sizeof(keys) / sizeof(keys[0]);
      size_t c = pass ? (n < 1048576 ? n : 1048576) : cap;
    for (size_t k = 0; k < kn; k++) {
        const char *key = kp[k];
        size_t kl = strlen(key);
        for (size_t i = 0; i + kl < c; i++) {
            if (tolower((unsigned char)raw[i]) != tolower((unsigned char)key[0])) continue;
            size_t j = 0;
            while (j < kl && i + j < c &&
                   tolower((unsigned char)raw[i + j]) == tolower((unsigned char)key[j])) j++;
            if (j != kl) continue;
            const char *s = raw + i + kl;
            const char *e = s + 160;
            if (e > raw + c) e = raw + c;
            uint32_t v = date_from_text(s, e);
            if (v) return v;
        }
    }
    }
    /* URL 兜底：/2026/12-13/、/2026-12-13/、/20261213/ */
    if (url) {
        const char *u = url;
        uint32_t v = date_from_text(u, u + strlen(u));
        if (v) return v;
    }
    return 0;
}
