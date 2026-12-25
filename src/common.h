#ifndef BEARWEB_COMMON_H
#define BEARWEB_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <ctype.h>
#include <signal.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <pthread.h>

#define BW_VERSION "3.99.44"
#define DOCREC 64
#define MAX_TERM 64
#define TERM_MAGIC 0x57425331u /* "WB S1" */

typedef struct { uint8_t *p; size_t len, cap; } Buf;

void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
int utf8_ok(const char *s, size_t n);
int gz_deflate(const void *src, size_t n, void **out, size_t *outn);
void buf_init(Buf *b);
void utf8_clean(char *s);
void buf_free(Buf *b);
void buf_add(Buf *b, const void *d, size_t n);
void buf_byte(Buf *b, uint8_t c);
void buf_str(Buf *b, const char *s);
void buf_printf(Buf *b, const char *fmt, ...);
void buf_vint(Buf *b, uint64_t v);
uint64_t vint_get(const uint8_t **pp, const uint8_t *end);
void buf_json(Buf *b, const char *s);
void buf_jsonn(Buf *b, const char *s, size_t n);
uint64_t hash64(const void *data, size_t n);

/* URL 工具（实现在 url.c，声明原本只在 net.h，别的 .c 包含不到就会当成返回 int） */
char *url_normalize(const char *url);
char *url_resolve(const char *base, const char *href);
int url_host_of(const char *url, char *out, size_t n);
int url_host_of_len(const char *url, uint32_t urllen, char *out, size_t n);
int url_is_interesting(const char *url);
int site_host_match(const char *host, const char *site);

typedef void (*tok_fn)(void *ctx, const char *term, uint32_t len);
void tokenize(const char *s, size_t n, tok_fn cb, void *ctx, uint32_t *count);
int lex_lookup(const char *w, int len);
int lex_tail_suggest(const char *q, int qlen, char out[][72], int maxn);
void lex_segment(const char *s, size_t n, tok_fn cb, void *ctx, uint32_t *count);
void tokenize_query(const char *s, size_t n, tok_fn cb, void *ctx, uint32_t *count);

/* ---------- segment ---------- */
typedef struct {
    char dir[1024];
    uint32_t base, ndocs, nterms;
    double avgdl;
    const uint8_t *terms; size_t terms_len;
    const uint64_t *offs;
    const uint8_t *post; size_t post_len;
    const uint8_t *docs; size_t docs_len;
    const uint8_t *strs; size_t strs_len;
    const uint8_t *body; size_t body_len;
    int magic_ok;      /* 仅加载期用：并行打开时标记这一格是否有效，装载完清 0 */
} Seg;

typedef struct {
    uint64_t hash;
    uint32_t indeg;
    char *text;
    uint32_t tlen;
} AnchorEnt;

typedef struct {
    AnchorEnt *ents;
    size_t n, cap;
    size_t *idx;      /* 开放寻址索引：ents 下标 +1，0 表示空 */
    size_t icap;
} AnchorDb;

int anchor_load(AnchorDb *a, const char *dir);
const AnchorEnt *anchor_find(const AnchorDb *a, uint64_t h);
void anchor_free(AnchorDb *a);

typedef struct {
    char root[1024];
    Seg *segs;
    int nseg;
    uint64_t ndocs;
    double avgdl;
    AnchorDb anchors;
    const char **titles;
    uint32_t *titlelens;
    size_t ntitles;
    int nhosts;
} Db;

typedef struct { char host[128]; int n; } SiteCount;

/* 站点索引：host → docid 列表 */
typedef struct { char host[128]; uint32_t *docs; int n, cap; } SiteDocs;
typedef struct { SiteDocs *e; int n, cap; } SiteIdx;
int siteidx_build(SiteIdx *si, Db *db);
int siteidx_collect(const SiteIdx *si, const char *site, uint32_t **out, int *outn);
void siteidx_free(SiteIdx *si);
int siteidx_hosts(const SiteIdx *si);
int siteidx_save(const SiteIdx *si, const char *dbdir, uint64_t covered);
int siteidx_load(SiteIdx *si, const char *dbdir, uint64_t *covered);

extern int g_sortby;
extern int g_refetch;
extern int g_no_resume;
extern int g_force;   /* --refetch：种子按"库里没有"判重，不看 seen.dat */
extern __thread int g_date_days;
extern __thread int g_fresh;  /* >0 时只看最近 N 天；线程局部，并发请求各管各的 */
int db_siteidx_load_ready(Db *db);
int db_suggest(Db *db, const char *q, char out[][128], int maxn);

typedef struct {
    const char *title; uint32_t titlelen;
    const char *url; uint32_t urllen;
    const char *body; uint32_t bodylen;
    uint64_t fetched;
    uint32_t flags;
    uint32_t date;   /* yyyymmdd，0 表示未知 */
} DocInfo;

typedef struct { int seg; uint32_t local; float score; int dups; } Hit;
void db_siteidx_init(Db *db);
int db_siteidx_hosts(void);
int cmd_siteidx(const char *dbdir);
int cmd_mini(const char *dbdir, int want, const char *outfile, int bodycap);
int db_site_timeline(Db *db, const char *site, int want, Hit **hits_out, int *nhits,
                     int *matched, double *ms);
int db_related(Db *db, const char *q, const Hit *hits, int nhits, char out[][96], int maxn);

int db_open(Db *db, const char *dir);
void db_open_extras(Db *db);
void db_close(Db *db);
void db_warmup(Db *db);
void doc_get(const Seg *s, uint32_t local, DocInfo *di);

/* 近重复折叠（转载/洗稿） */
int cmd_neardup(const char *dbdir, int list);
int near_load(const char *dbdir);
int near_fold(Db *db, Hit *hits, int nh);
int near_active(void);

/* ---------- commands ---------- */
int cmd_crawl(const char *dbdir, char **seeds, int nseeds, int max_pages,
              int depth, int threads, double delay_ms, int rebuild);
int cmd_search(const char *dbdir, const char *query, int n, int page);
int cmd_shell(const char *dbdir);
int cmd_newest(const char *dbdir);
int cmd_update(const char *dbdir, const char *smfile, int max_pages, int threads, int delay_ms,
               const char *since);
int cmd_discover(const char *dbdir, const char *outfile);
int cmd_serve(const char *dbdir, int port, const char *bindaddr);
int cmd_stats(const char *dbdir);
int cmd_doctor(const char *dbdir);
int cmd_dedupe(const char *dbdir, int per_seg, int apply, int drop_listing, int fix_date);
int syn_variants(const char *q, char out[][512], int maxn);
int cmd_rss(char **urls, int nurls, const char *outfile, int max_per);
int cmd_sync(const char *dbdir, const char *feedsfile, int max_pages, int days, int threads, int delay_ms);
int cmd_import(const char *dbdir, const char *path);
int cmd_import2(const char *dbdir, const char *path, int per_seg);
int cmd_dump(const char *dbdir, const char *outfile);
int cmd_sitemap(const char *index_url, const char *outfile, int since, int maxn, int depth);
int cmd_export(const char *dbdir, const char *outfile, char **queries, int nq, int per, int sortby);

typedef struct { char tok[24][80]; int nt; } QueryTokens;

int search_run(Db *db, const char *query, int want, Hit **hits, int *nhits,
               int *matched, QueryTokens *qt, double *ms, char *err, size_t errlen,
               SiteCount *facets, int maxfacets, int *nfacets, int sortby);
void build_snippet(const DocInfo *di, const QueryTokens *qt, Buf *out);
size_t body_start(const DocInfo *di, int probe);   /* 跳过导航栏/标题重复，找到正文起点 */
void build_title_html(const DocInfo *di, const QueryTokens *qt, Buf *out);

/* ui */
extern const unsigned char UI_HTML_DATA[];
extern const unsigned int UI_HTML_LEN;

#endif
