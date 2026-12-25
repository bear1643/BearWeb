# BearWeb 3.99.44

中文 | [English](README.en.md)

A **hand-written web search engine**: it crawls pages, builds its own inverted index, and serves search results — no third-party search API, no Elasticsearch/Lucene, no libcurl. One C binary.

```
Crawl (爬虫) ──> Parse HTML/links ──> Segmented inverted index ──> BM25 ranking ──> Built-in HTTP service + web UI
```

> Full Chinese release history lives in [README.md](README.md). This file is the English user guide.

## License & Build

- **License**: all self-written code is under the **MIT License**, Copyright (c) 2026 BearSearch; see `LICENSE`.
- The host binary dynamically links the system OpenSSL (Apache-2.0); third-party attribution is in [THIRD_PARTY-LICENSES.en.md](THIRD_PARTY-LICENSES.en.md).
- **This repository contains only source, scripts, docs and examples**. Prebuilt binaries (`.so` / `.aar` / ELF) and crawled corpora are not distributed; build them yourself with `build.sh`.
- **Dependencies**: gcc, libssl-dev, zlib headers, and python3 (used to generate the embedded C headers from HTML templates).
  Debian/Ubuntu: `sudo apt install build-essential libssl-dev zlib1g-dev python3`.
- **Build**: `./build.sh` produces `bearweb` and `libbearlive.so`; the SDK cross-compile script is `sdk/build_so.sh`.
- **Docs**: module and search pipeline overview in [docs/ARCHITECTURE.en.md](docs/ARCHITECTURE.en.md); C ABI and Android examples in [sdk/README-SDK.en.md](sdk/README-SDK.en.md).

## Quick Start

```sh
# 1. Build (outputs to the repository root)
./build.sh

# 2. Crawl the built-in seed sites to build an index (any db dir works; ~/.bearweb shown)
./bearweb crawl --db ~/.bearweb --max 1200 --depth 2

# 3. Start the local search service; open http://127.0.0.1:8080 in a browser
./bearweb serve --db ~/.bearweb --port 8080
```

## Command Reference

| Command | Purpose |
|---|---|
| `crawl` | Crawl pages and build/update the index; uses built-in seeds when no URL is given |
| `search` | Command-line search; `-t` sorts by time; no query returns latest additions |
| `serve` | Start the built-in HTTP service and web UI |
| `shell` | Interactive search (index loaded once) |
| `stats` | Index statistics |
| `live` | Live search: skips the local index, pulls RSS/Atom and matches on the spot |
| `update` | Incremental update: fetch only articles newer than the local index via sitemap `lastmod` |
| `discover` | Read each site's robots.txt to discover sitemaps and write them to a seed list |
| `sitemap` | Parse a sitemap, pick recent URLs by `lastmod` into a seed file |
| `import` / `dump` | Import / export TSV corpora |
| `export` | Export an offline HTML snapshot |
| `newest` | Latest dates and per-site latest |
| `vacuum` | Merge small segments (leaves a `.bak` in the db dir) |

### Query Syntax

| Syntax | Meaning |
|---|---|
| `+must` | Result must contain the term |
| `-exclude` | Result must not contain the term |
| `"phrase"` | Exact phrase match |
| `site:example.com` | Restrict to a site |

> Common option `--db DIR` sets the index directory; see `./bearweb help` for the full list.

## Features

- **Hand-written HTTPS client**: socket + OpenSSL; SNI, chunked encoding, gzip/deflate decompression, 301/302/303/307/308 redirects (up to 6 hops). libcurl headers are unavailable on the host, so this is all hand-written.
- **Hand-written HTML parser**: extracts `<title>`, strips `script/style/comments`, line-breaks block tags, decodes HTML entities, and transcodes GBK/GB2312/GB18030 to UTF-8 via iconv on the host.
- **robots.txt**: before the first visit to a host, fetches `/robots.txt`, honors `Disallow` prefixes for `User-agent: *` and `Crawl-delay` (capped at 5 s); skips sites with `Disallow: /`.
- **Anchor index**: collects the visible text in `<a>` links into `anchor.dat`; how others describe a page becomes a ranking signal, and in-link count is a simple authority estimate.
- **Resume crawl**: `frontier.dat` holds the pending queue and `done.dat` the crawled hashes; after a kill, re-running the same command continues without losing queued links.
- **Multi-threaded crawler**: work queue + condition variable, per-host rate limiting (default 300 ms/host), `seen` hash dedup across runs; binary extensions (images/video/archives/PDF) are skipped automatically.
- **Segmented inverted index**: when a posting reaches a threshold it is flushed to a segment; searchable while crawling; dictionary binary search, mmap reads, no data loss on exit.
- **Tokenizer**: CJK single characters + bigrams (query side uses bigrams only for precision); Latin terms split on `[a-z0-9_+#.]` and lowercased.
- **Search suggestions**: `/api/suggest?q=` matches substrings over page titles (no third-party dictionary); the dropdown supports ↑↓ and Esc.
- **Source distribution**: the results page aggregates hit counts by site; one click searches within that site.
- **Published-date extraction + time sorting**: date taken from `article:published_time`, JSON-LD `datePublished`, `pubdate`, and URL paths like `/2026/12-13/`; results can be switched to time order.
- **Related search**: takes ~30 bytes of context around query hits, matches against an embedded ~58k-word Chinese word list generated at build time (no jieba at runtime), boosts terms appearing in titles, and composes `query + related`.
- **Default AND**: all terms must appear on the page (like mainstream engines); it falls back to OR only on zero hits.
- **BM25 ranking** (k1=1.2, b=0.75) with title boost, site filter, and ultra-frequent-term suppression.
- **Built-in HTTP service + UI**: `/`, `/api/search?q=&p=`, `/api/stats`; the UI is compiled into the binary (`embed.py` turns `ui.html` into a C array), so a single binary can be distributed.
- **Offline HTML snapshot**: `bearweb export` writes static HTML (inline styles, no JS, no external assets) that works offline and prints directly.

## Index Layout

```
bearweb.db/
├── seg.meta        one line per segment: base, docs, terms, postings
├── segNNNNNN/
│   ├── terms.dat   dictionary: term\0 + varint(posting offset, df)
│   ├── post.dat    posting: varint(docid delta, tf, field)
│   ├── docs.dat    fixed 64-byte record per page (doclen/title/URL/body offset-len/fetched)
│   ├── strs.dat    title and URL string pool
│   └── body.dat    body text (for snippets; source page not re-read)
├── seen.dat        crawled URL hash set (incremental dedup, appended while crawling)
├── anchor.dat      anchor table: target URL hash + in-link count + anchor text
└── INFO            statistics
```

## Source Layout

| File | Role |
|---|---|
| `src/main.c` | Subcommands and argument parsing |
| `src/http.c` | TLS client, chunked/gzip decoding, redirects |
| `src/html.c` | HTML parsing, entity decoding, encoding conversion, link extraction |
| `src/url.c` | URL parse/normalize/relative resolve, crawlability check |
| `src/crawl.c` | Multi-threaded crawler, tokenizer, index build, segment flush |
| `src/query.c` | Dictionary lookup, BM25, query syntax, snippet highlighting |
| `src/serve.c` | HTTP service and JSON API |
| `src/ui.html` | Search UI (embedded at build time) |
| `src/util.c` | Buffer, varint, UTF-8 tokenization, hash |

See [docs/ARCHITECTURE.en.md](docs/ARCHITECTURE.en.md) for the full module list, pipeline, and concurrency model.

## Limitations

- Crawls static HTML only; it does not execute JavaScript (SPA pages yield no body).
- No distributed mode; authority is approximated by in-link count (not iterated PageRank), and repeated nav links inflate the home page's weight.
- If a thread accumulates a large backlog at crawl end, the last small segment may not be flushed; already-flushed segments are always searchable. The flusher forces a segment every 60 pages or 8 MB of body.
- Results are deduplicated in three layers (URL normalization / body fingerprint / title prefix), so "about N results" is the deduped count.
- Single-machine index: comfortable up to roughly a million pages (bounded by memory and a 2-core limit).
- If a crawl thread makes no progress for 150 s, the watchdog logs a note and finishes with the already flushed segments; it does not hang.
- On Android bionic there is no `iconv`; non-UTF-8 pages are returned as-is and may show mojibake. The host keeps transcoding.

## Android SDK / AAR

The live-search kernel can be packaged as a standalone SDK: a Linux x86_64 host `.so`, Android `.so` for `arm64-v8a` / `armeabi-v7a` / `x86_64`, and an AAR carrying the three ABI native libraries plus the JNI bridge class `com.bearweb.live.BearLive`. See [sdk/README-SDK.en.md](sdk/README-SDK.en.md) for integration, C ABI, Python ctypes example, and known limits; the cross-compile script and JNI bridge source are in `sdk/`.

- The host `.so` exports only 4 C functions; the Android `.so` additionally exports 3 `Java_com_bearweb_live_BearLive_*` JNI methods.
- This environment has no Android device/emulator; the Android `.so` and AAR are checked only by static build, architecture/dependency/symbol read-back, and have not been verified on a device.

## Contributing

See [CONTRIBUTING.en.md](CONTRIBUTING.en.md). Submissions are contributed under the MIT License in `LICENSE`.
