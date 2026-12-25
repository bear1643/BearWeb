#include "common.h"
#include "lexicon.h"

/* 词表按字节序排好，二分查找 */
int lex_lookup(const char *w, int len) {
    int lo = 0, hi = LEX_N - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        const char *x = LEX[mid];
        size_t xl = strlen(x);
        size_t cmpl = (size_t)len < xl ? (size_t)len : xl;
        int c = cmpl ? memcmp(x, w, cmpl) : 0;
        if (c == 0 && xl < (size_t)len) c = -1;
        if (c == 0 && xl == (size_t)len) return 1;
        if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0;
}

static size_t chlen(const char *s, size_t n) {
    if (!n) return 0;
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0 && n >= 2) return 2;
    if ((c & 0xF0) == 0xE0 && n >= 3) return 3;
    if ((c & 0xF8) == 0xF0 && n >= 4) return 4;
    return 1;
}

/* 正向最大匹配：优先取词典里最长的词，最多 4 个汉字；词典未收录则整字跳过 */
void lex_segment(const char *s, size_t n, tok_fn cb, void *ctx, uint32_t *count) {
    size_t i = 0;
    uint32_t cnt = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i += chlen(s + i, n - i); continue; }
        size_t best = 0;
        size_t cl = chlen(s + i, n - i);
        if (cl < 3) { i += cl; continue; }
        /* 逐字前进，尝试 4/3/2 字词 */
        size_t off = 0, chars = 0;
        while (i + off < n && chars < 4) {
            size_t l = chlen(s + i + off, n - i - off);
            if (l < 3) break;
            off += l;
            chars++;
        }
        for (size_t tryl = off; tryl >= 3; tryl -= 3) {
            int ok = 1;
            size_t acc = 0;
            while (acc < tryl) {
                size_t l = chlen(s + i + acc, n - i - acc);
                if (l != 3) { ok = 0; break; }
                acc += l;
            }
            if (!ok || (tryl % 3)) continue;
            if (lex_lookup(s + i, (int)tryl)) { best = tryl; break; }
        }
        if (best) {
            if (cb) cb(ctx, s + i, (uint32_t)best);
            cnt++;
            i += best;
        } else {
            i += cl;
        }
    }
    if (count) *count = cnt;
}

/* 错字建议：把查询的前 n-1 个字符当前缀，在词典里找"只差最后一个字"的词。
   词典是字节序排好的，"大模形" → 前缀"大模" → 扫出"大模型""大模块"。
   只对中文有效（英文词典里没有），且只在查询零结果时调用。 */
int lex_tail_suggest(const char *q, int qlen, char out[][72], int maxn) {
    if (qlen < 6 || qlen > 60) return 0;          /* 至少两个汉字 */
    int plen = qlen - 3;                          /* 去掉最后一个 3 字节汉字 */
    int lo = 0, hi = LEX_N - 1, pos = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (strncmp(LEX[mid], q, (size_t)plen) >= 0) { pos = mid; hi = mid - 1; }
        else lo = mid + 1;
    }
    if (pos < 0) return 0;
    int n = 0;
    for (int i = pos; i < LEX_N && n < maxn; i++) {
        const char *x = LEX[i];
        if (strncmp(x, q, (size_t)plen)) break;
        if ((int)strlen(x) != qlen) continue;
        if (!strcmp(x, q)) continue;
        snprintf(out[n], 72, "%s", x);
        n++;
    }
    return n;
}
