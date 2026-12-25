# BearWeb Architecture

[中文](ARCHITECTURE.md) | English

This document matches source `3.99.44` and describes module responsibilities, the search pipeline, and the concurrency model. For a getting-started guide see [README](../README.en.md); the public C interface is in [sdk/README-SDK.en.md](../sdk/README-SDK.en.md).

![BearWeb architecture pipeline](architecture.svg)

## Overview

```
Crawl ──> Parse (HTML/links/date) ──> Tokenize ──> Segmented inverted index
                                                        │
                              Query parse ──> Candidates ──> BM25 score ──> Boost/fold ──> Results
                                                        │
                              Built-in HTTP service + web UI (/api/search, /api/live …)
```

The kernel is plain C (`gnu11`) linked against system OpenSSL, zlib and pthread; it **does not depend on** libcurl, Elasticsearch, Lucene, or any third-party search API.

## Directories and Modules

### Commands and Dispatch

| File | Responsibility |
|---|---|
| `main.c` | Command entry and argument parsing, dispatched to the `cmd_*` subcommands; `help` prints usage |

### Crawl and Parse

| File | Responsibility |
|---|---|
| `http.c` | HTTP GET, follow redirects, gzip decompression, response body/type/location |
| `url.c` | URL normalization, relative-link resolution, host extraction, crawlability check, site match |
| `html.c` | Extract title/body/links from HTML, date extraction, encoding and entity handling |
| `lex.c` | CJK/Latin tokenization (dictionary `lexicon.h` + bigrams), dictionary lookup, query tail suggestions |
| `crawl.c` | Crawl queue, crawl threads, depth/pages/delay control, seed-site index build |
| `update.c` | Incremental update, `newest` (latest dates / per-site latest), `discover` (robots.txt to sitemap) |
| `rss.c` | RSS/Atom fetch and parsing; `sync` feeds subscription items into the index |
| `sitemap.c` | sitemap XML parsing, filter recent URLs by `lastmod` |

### Index and Search

| File | Responsibility |
|---|---|
| `query.c` | Index open/warmup, query tokenization and syntax parsing, inverted candidates, BM25 scoring, title and freshness boost, pagination |
| `syn.c` | Synonym / word-form expansion |
| `near.c` | Near-duplicate detection and result folding |
| `siteidx.c` | Site index build, save/load, per-site aggregation |
| `dedupe.c` | In-library dedup, listing/tag-page sinking, date repair |
| `export.c` | Offline HTML snapshot export, TSV dump |
| `mini.c` | Lightweight offline package (mini BLOB) export |
| `doctor.c` | Index health check |

### Service and SDK Exit

| File | Responsibility |
|---|---|
| `serve.c` | Built-in HTTP service, routing, result cache, click logging, suggestions/hot terms/stats; live requests run on a separate thread |
| `live.c` | Live-search kernel: shared by the CLI subcommand and `libbearlive.so` |
| `jni_bridge.c` | JNI bridge, lets Android call `libbearlive.so` |
| `bearlive.h` | Public C ABI declarations (`BLRItem` / `BLResult`, search/free/version) |

### Build-Time Generation

| File | Responsibility |
|---|---|
| `embed.py` | Generate embedded C headers from HTML templates (`ui_html.h` / `mini_html.h`) |
| `gen_lex.py` | Generate lexer-related headers |

## Search Pipeline

1. **Query parse**: parse `+must`, `-exclude`, `"phrase"`, `site:example.com`, and plain terms.
2. **Candidates**: pull candidate documents from the inverted index, accumulating term frequency and document length per term.
3. **BM25 score**: `k1 = 1.2`, `b = 0.75`, with IDF; document length is normalized by average document length `avgdl`.
4. **Boost**: title hits add a boost (one step up); freshness decays linearly within two years, capped at a 15% penalty.
5. **Fold and sort**: fold near-duplicate documents, sink listing/tag pages to the bottom, then sort by score and paginate.

## Storage Model

- The index is organized by **segment**: segment buffer + varint encoding; document records are fixed length `DOCREC = 64`.
- Each dictionary entry records its document list and term frequency; the library stores the total document length and `avgdl`.
- Site index, clicks/favorites are sidecar files; `vacuum` merges small segments and keeps a `.bak` in the db dir.

## Concurrency and Caching

- The `serve` main thread accepts requests; `/api/live` is handed to an independent detached thread that pulls RSS and matches on the spot, without blocking the main query, with a concurrency cap.
- Site index access uses a read-write lock; search results and live results each carry a TTL cache, so paging/re-ranking does not re-fetch.
- Live search does not read the local index; it pulls RSS/Atom from sources and matches on the spot.

## Interfaces and Build

- **Host executable**: `build.sh` produces `bearweb` (CLI) and `libbearlive.so` (shared library).
- **Android cross-compile**: `sdk/build_so.sh` builds `libbearlive.so` for the target ABI; headers and Android examples are in `sdk/`.
- **C ABI**: `bear_live_search(query, limit, fetch_n, out)`, `bear_live_free(result)`, `bear_live_version()`; see `bearlive.h`.

## Boundaries

- The repository contains only source, scripts, docs and examples; prebuilt binaries (`.so` / `.aar` / ELF) and crawled corpora are not distributed with the source.
- Android `.so` / AAR / APK must be built under the matching toolchain; this repository ships no signing keys.
