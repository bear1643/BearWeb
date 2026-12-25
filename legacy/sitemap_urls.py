#!/usr/bin/env python3
"""从 sitemap（含 sitemapindex）里抽文章 URL，输出给 bearweb crawl 用的种子文件。
用法: sitemap_urls.py out.txt [sitemap_url ...]"""
import sys, re, gzip, io, time, urllib.request

OUT = sys.argv[1]
ROOTS = sys.argv[2:] or [
    'https://www.qbitai.com/wp-sitemap.xml',
    'https://www.leiphone.com/sitemap.xml',
]
UA = {'User-Agent': 'Mozilla/5.0 (compatible; BearWeb/1.4)'}

def get(url):
    req = urllib.request.Request(url, headers=UA)
    with urllib.request.urlopen(req, timeout=30) as r:
        data = r.read()
        if r.headers.get('Content-Encoding') == 'gzip' or url.endswith('.gz'):
            data = gzip.decompress(data)
        return data.decode('utf-8', 'replace')

def locs(xml):
    return re.findall(r'<loc>\s*([^<\s]+)\s*</loc>', xml)

seen_root, urls, queue = set(), [], list(ROOTS)
while queue:
    u = queue.pop(0)
    if u in seen_root or len(seen_root) > 60:
        continue
    seen_root.add(u)
    try:
        xml = get(u)
    except Exception as e:
        print('!!', u, e, file=sys.stderr)
        continue
    if '<sitemapindex' in xml:
        for child in locs(xml):
            queue.append(child)
        print('index', u, '->', len(locs(xml)), 'children', file=sys.stderr)
    else:
        got = locs(xml)
        urls.extend(got)
        print('urls', u, len(got), file=sys.stderr)
    time.sleep(1)

# 只留文章页：过滤掉标签/分类/作者/列表页
bad = ('/tag/', '/tags/', '/category/', '/author/', '/page/', '/topic/',
       '/search', '/about', '/contact', '/privacy', '/login', '/signup')
keep = []
for u in urls:
    lu = u.lower()
    if any(b in lu for b in bad):
        continue
    if lu.endswith(('.jpg', '.png', '.pdf', '.zip', '.mp4', '.xml', '.gz', '.txt', '.json')):
        continue
    keep.append(u)

seen = set()
with open(OUT, 'w', encoding='utf-8') as f:
    for u in keep:
        if u in seen:
            continue
        seen.add(u)
        f.write(u + '\n')
print('total', len(seen), file=sys.stderr)
