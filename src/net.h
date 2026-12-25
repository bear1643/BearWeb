#ifndef BEARWEB_NET_H
#define BEARWEB_NET_H

#include "common.h"

char *url_normalize(const char *url);
char *url_resolve(const char *base, const char *href);
int url_host_of(const char *url, char *out, size_t n);
int url_is_interesting(const char *url);

typedef struct {
    int status;
    char *body;
    size_t len;
    char ctype[128];
    char location[2048];
    int ok;
} HttpResponse;

int http_get(const char *url, HttpResponse *r, int timeout_ms, size_t maxbody);
void http_free(HttpResponse *r);
int gz_inflate(const void *in, size_t inlen, Buf *out);

/* html */
typedef struct {
    char *title;
    char *text;
    size_t textlen;
} HtmlDoc;

uint32_t html_date(const char *raw, size_t n, const char *url);
int html_parse(const char *html, size_t n, const char *base_url, const char *ctype, HtmlDoc *out);
void html_free(HtmlDoc *d);
int html_links(const char *raw, size_t n, const char *base_url, const char *ctype,
               void (*cb)(void *ctx, const char *url, const char *anchor), void *ctx);

/* fetch + parse one page, following redirects; returns final url in out_url */
int fetch_page(const char *url, HtmlDoc *doc, char *out_url, size_t outsz, char *err, size_t errlen);

#endif
