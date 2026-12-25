#include "common.h"
#include <zlib.h>

/* ---------------- memory ---------------- */
void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "bsearch: out of memory (%zu bytes)\n", n); exit(2); }
    return p;
}
void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { fprintf(stderr, "bsearch: out of memory (%zu bytes)\n", n); exit(2); }
    return q;
}
char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

/* ---------------- buffer ---------------- */
void buf_init(Buf *b) { b->p = NULL; b->len = b->cap = 0; }
void buf_free(Buf *b) { free(b->p); b->p = NULL; b->len = b->cap = 0; }

static void buf_reserve(Buf *b, size_t need) {
    if (b->len + need <= b->cap) return;
    size_t c = b->cap ? b->cap : 512;
    while (c < b->len + need) c *= 2;
    b->p = xrealloc(b->p, c);
    b->cap = c;
}
void buf_add(Buf *b, const void *d, size_t n) {
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->p + b->len, d, n);
    b->len += n;
}
void buf_byte(Buf *b, uint8_t c) { buf_reserve(b, 1); b->p[b->len++] = c; }
void buf_vint(Buf *b, uint64_t v) {
    while (v >= 0x80) { buf_byte(b, (uint8_t)(v | 0x80)); v >>= 7; }
    buf_byte(b, (uint8_t)v);
}
void buf_str(Buf *b, const char *s) { buf_add(b, s, strlen(s)); }
void buf_printf(Buf *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) { buf_add(b, tmp, (size_t)n); return; }
    char *big = xmalloc((size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    buf_add(b, big, (size_t)n);
    free(big);
}
void buf_json(Buf *b, const char *s) { buf_jsonn(b, s, strlen(s)); }
void buf_jsonn(Buf *b, const char *s, size_t n) {
    buf_byte(b, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"': buf_str(b, "\\\""); break;
            case '\\': buf_str(b, "\\\\"); break;
            case '\n': buf_str(b, "\\n"); break;
            case '\r': buf_str(b, "\\r"); break;
            case '\t': buf_str(b, "\\t"); break;
            default:
                if (c < 0x20) buf_printf(b, "\\u%04x", c);
                else buf_byte(b, c);
        }
    }
    buf_byte(b, '"');
}
uint64_t vint_get(const uint8_t **pp, const uint8_t *end) {
    uint64_t v = 0;
    int shift = 0;
    const uint8_t *p = *pp;
    while (p < end && shift <= 63) {
        uint8_t c = *p++;
        v |= (uint64_t)(c & 0x7f) << shift;
        if (!(c & 0x80)) break;
        shift += 7;
    }
    *pp = p;
    return v;
}

/* ---------------- hash ---------------- */
/* 就地剔除非法 UTF-8 字节，避免摘要/标题里出现半个汉字 */
void utf8_clean(char *s) {
    unsigned char *r = (unsigned char *)s, *w = r;
    while (*r) {
        int n = 0;
        if (*r < 0x80) n = 1;
        else if ((*r & 0xE0) == 0xC0) n = 2;
        else if ((*r & 0xF0) == 0xE0) n = 3;
        else if ((*r & 0xF8) == 0xF0) n = 4;
        if (!n) { r++; continue; }
        int ok = 1;
        for (int i = 1; i < n; i++) if ((r[i] & 0xC0) != 0x80) { ok = 0; break; }
        if (!ok) { r++; continue; }
        for (int i = 0; i < n; i++) *w++ = r[i];
        r += n;
    }
    *w = 0;
}

uint64_t hash64_seed(const void *data, size_t n, uint64_t h) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
uint64_t hash64(const void *data, size_t n) {
    return hash64_seed(data, n, 1469598103934665603ULL);
}

/* ---------------- utf8 ---------------- */
static uint32_t cp_next(const uint8_t *s, size_t n, size_t *i) {
    size_t p = *i;
    if (p >= n) return 0;
    uint8_t c = s[p];
    if (c < 0x80) { *i = p + 1; return c; }
    if ((c & 0xE0) == 0xC0 && p + 1 < n) { *i = p + 2; return ((uint32_t)(c & 0x1F) << 6) | (s[p+1] & 0x3F); }
    if ((c & 0xF0) == 0xE0 && p + 2 < n) { *i = p + 3; return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[p+1] & 0x3F) << 6) | (s[p+2] & 0x3F); }
    if ((c & 0xF8) == 0xF0 && p + 3 < n) { *i = p + 4; return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[p+1] & 0x3F) << 12) | ((uint32_t)(s[p+2] & 0x3F) << 6) | (s[p+3] & 0x3F); }
    *i = p + 1;
    return c;
}
static int cp_enc(uint32_t c, char *out) {
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0x800) { out[0] = (char)(0xC0 | (c >> 6)); out[1] = (char)(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000) { out[0] = (char)(0xE0 | (c >> 12)); out[1] = (char)(0x80 | ((c >> 6) & 0x3F)); out[2] = (char)(0x80 | (c & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | (c >> 18)); out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F)); out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}
static int is_cjk(uint32_t c) {
    return (c >= 0x3040 && c <= 0x30FF) ||   /* kana */
           (c >= 0x3400 && c <= 0x4DBF) ||
           (c >= 0x4E00 && c <= 0x9FFF) ||
           (c >= 0xF900 && c <= 0xFAFF) ||
           (c >= 0xAC00 && c <= 0xD7AF) ||   /* hangul */
           (c >= 0x20000 && c <= 0x2FA1F);
}
static int is_word(uint32_t c) {
    if (c < 0x80) return isalnum((int)c) || c == '_';
    return (c >= 0xC0 && c <= 0x2AF); /* latin supplements, keep simple */
}

/* Emit tokens from a text region. Rules:
   - CJK runs: emit unigrams + bigrams
   - ASCII/latin words: lowercased; '_' kept, and sub-parts also emitted */
static void tokenize_mode(const char *str, size_t n, tok_fn cb, void *ctx, uint32_t *count, int query_mode) {
    const uint8_t *s = (const uint8_t *)str;
    size_t i = 0;
    char tmp[2 * MAX_TERM + 8];
    while (i < n) {
        size_t start = i;
        uint32_t c = cp_next(s, n, &i);
        if (!c) break;
        if (is_cjk(c)) {
            uint32_t cps[128];
            int k = 0;
            cps[0] = c; k = 1;
            size_t j = i;
            while (j < n && k < 128) {
                size_t save = j;
                uint32_t c2 = cp_next(s, n, &j);
                if (!is_cjk(c2)) { j = save; break; }
                cps[k] = c2; k++;
            }
            if (k == 1 || !query_mode) {
                for (int a = 0; a < k; a++) {
                    int l = cp_enc(cps[a], tmp);
                    cb(ctx, tmp, (uint32_t)l);
                    if (count) (*count)++;
                }
            }
            for (int a = 0; a + 1 < k; a++) {
                int l = cp_enc(cps[a], tmp);
                l += cp_enc(cps[a + 1], tmp + l);
                cb(ctx, tmp, (uint32_t)l);
                if (count) (*count)++;
            }
            i = j;
            continue;
        }
        if (is_word(c)) {
            int len = 0;
            size_t p = start;
            while (p < n) {
                size_t save = p;
                uint32_t c2 = cp_next(s, n, &p);
                if (!is_word(c2)) { p = save; break; }
                char enc[4];
                int l = cp_enc(c2, enc);
                for (int q = 0; q < l; q++) {
                    unsigned char ch = (unsigned char)enc[q];
                    if (ch < 0x80) enc[q] = (char)tolower(ch);
                }
                if (len + l <= MAX_TERM) { memcpy(tmp + len, enc, (size_t)l); len += l; }
                /* words longer than MAX_TERM are consumed but not indexed as a whole */
            }
            i = p;
            if (len > 0 && len <= MAX_TERM) {
                cb(ctx, tmp, (uint32_t)len);
                if (count) (*count)++;
                /* split on '_'：首段从 0 起，首个下划线之前的片段不能丢；
                   不含下划线的词不再重复发整词 */
                int has_us = 0;
                for (int q = 0; q < len; q++) if (tmp[q] == '_') { has_us = 1; break; }
                if (has_us) {
                    int seg0 = 0;
                    for (int q = 0; q <= len; q++) {
                        if (q == len || tmp[q] == '_') {
                            int sl = q - seg0;
                            if (sl >= 2) {
                                cb(ctx, tmp + seg0, (uint32_t)sl);
                                if (count) (*count)++;
                            }
                            seg0 = q + 1;
                        }
                    }
                }
            }
            continue;
        }
        /* skip punctuation / space */
    }
}

void tokenize(const char *s, size_t n, tok_fn cb, void *ctx, uint32_t *count) {
    tokenize_mode(s, n, cb, ctx, count, 0);
}
void tokenize_query(const char *s, size_t n, tok_fn cb, void *ctx, uint32_t *count) {
    tokenize_mode(s, n, cb, ctx, count, 1);
}

/* 严格校验 UTF-8：用来挡住"半个汉字"被写进 JSON。
   标题、正文窗口都是在字节层面截断的，一旦切在多字节字符中间，
   浏览器 JSON.parse 会整体失败，而且报错位置离真正原因很远。 */
int utf8_ok(const char *s, size_t n) {
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    while (i < n) {
        unsigned char c = p[i];
        if (c < 0x80) { i++; continue; }
        int need;
        if (c >= 0xC2 && c <= 0xDF) need = 1;
        else if (c >= 0xE0 && c <= 0xEF) need = 2;
        else if (c >= 0xF0 && c <= 0xF4) need = 3;
        else return 0;
        if (i + (size_t)need >= n) return 0;
        for (int k = 1; k <= need; k++) if ((p[i + k] & 0xC0) != 0x80) return 0;
        i += (size_t)need + 1;
    }
    return 1;
}

/* gzip 压缩（不是裸 deflate）：浏览器要 Content-Encoding: gzip 时必须是 gzip 包装，
   windowBits 传 15+16 就是让 zlib 加 gzip 头尾和 CRC。成功返回 0。 */
int gz_deflate(const void *src, size_t n, void **out, size_t *outn) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return -1;
    size_t cap = deflateBound(&zs, (uLong)n) + 32;
    unsigned char *buf = (unsigned char *)xmalloc(cap);
    zs.next_in = (Bytef *)src;
    zs.avail_in = (uInt)n;
    zs.next_out = buf;
    zs.avail_out = (uInt)cap;
    int rc = deflate(&zs, Z_FINISH);
    if (rc != Z_STREAM_END) { deflateEnd(&zs); free(buf); return -1; }
    *outn = cap - zs.avail_out;
    deflateEnd(&zs);
    *out = buf;
    return 0;
}
