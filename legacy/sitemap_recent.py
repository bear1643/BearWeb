#!/usr/bin/env python3
"""按 <lastmod> 取某个站"最近 N 年"的文章 URL，输出成 crawl 用的种子文件。

为什么需要它：sitemap_index 里的子 sitemap 是**按建站时间顺序**排的（post-sitemap1 是
2009 年，post-sitemap48 才是 2026 年），直接 tail 抓到的可能是十几年前的老文章。
按 lastmod 筛一遍，才能在有限抓取量里拿到最新的内容。

用法:
    sitemap_recent.py out.txt <sitemap_index_url> [--since 2023] [--max 12000] [--depth 1]

    --since  只保留 lastmod >= 该年份（默认 2023）
    --max    最多输出多少条，按 lastmod 从新到旧取（默认 12000）
    --depth  子 sitemap 索引的展开层数（默认 1，够覆盖 sitemapindex→sitemap）
"""
import sys, re, time, gzip, urllib.request

UA = {'User-Agent': 'Mozilla/5.0 (compatible; BearWeb/1.5)'}


def fetch(url, retries=2):
    for k in range(retries + 1):
        try:
            req = urllib.request.Request(url, headers=UA)
            with urllib.request.urlopen(req, timeout=30) as r:
                data = r.read()
            if url.endswith('.gz') or data[:2] == b'\x1f\x8b':
                data = gzip.decompress(data)
            return data.decode('utf-8', 'replace')
        except Exception as e:
            # IncompleteRead 很常见：服务端没给全 Content-Length 声明的字节数，
            # 但拿到的那部分是完整 XML 前缀，能解析出大部分 <url> 就够用
            part = getattr(e, 'partial', None)
            if part:
                return part.decode('utf-8', 'replace')
            if k == retries:
                print('!!', url, type(e).__name__, e, file=sys.stderr)
                return ''
            time.sleep(1 + k)
    return ''


def locs(xml):
    return re.findall(r'<loc>\s*([^<\s]+)\s*</loc>', xml)


def pairs(xml):
    out = []
    for m in re.finditer(r'<url>\s*<loc>\s*([^<\s]+)\s*</loc>\s*(?:<lastmod>\s*([^<\s]+)\s*</lastmod>)?', xml):
        out.append((m.group(2) or '', m.group(1)))
    return out


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) < 2:
        print(__doc__)
        return 1
    out, root = args[0], args[1]
    since, cap, depth = '2023', 12000, 1
    for i, a in enumerate(sys.argv):
        if a == '--since' and i + 1 < len(sys.argv):
            since = sys.argv[i + 1]
        elif a == '--max' and i + 1 < len(sys.argv):
            cap = int(sys.argv[i + 1])
        elif a == '--depth' and i + 1 < len(sys.argv):
            depth = int(sys.argv[i + 1])

    layer, seen, got = [root], set(), []
    for d in range(depth + 1):
        nxt = []
        for u in layer:
            if u in seen:
                continue
            seen.add(u)
            xml = fetch(u)
            if not xml:
                continue
            if '<sitemapindex' in xml:
                nxt += locs(xml)
                print('index', u, '->', len(locs(xml)), file=sys.stderr)
            else:
                ps = pairs(xml)
                got += ps
                print('urls', u, len(ps), file=sys.stderr)
            time.sleep(0.3)
        layer = nxt

    got.sort(reverse=True)
    keep = [u for lm, u in got if lm >= since]
    print('total=%d since%s=%d' % (len(got), since, len(keep)), file=sys.stderr)
    with open(out, 'w', encoding='utf-8') as f:
        for u in keep[:cap]:
            f.write(u + '\n')
    print('wrote %d -> %s' % (min(len(keep), cap), out), file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main())