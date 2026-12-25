#!/usr/bin/env python3
"""从 jieba 词典生成内嵌中文词表（纯 CJK、2~4 字、按词频取前 N）。
只生成源文件，编译期不需要 jieba。"""
import os, sys

SRC = os.path.expanduser('~/.local/lib/python3.12/site-packages/jieba/dict.txt')
OUT = os.path.join(os.path.dirname(__file__), 'lexicon.h')
LIMIT = 60000
MINFREQ = 30

def cjk(ch):
    return '\u4e00' <= ch <= '\u9fff'

words = []
with open(SRC, encoding='utf-8') as f:
    for line in f:
        p = line.split()
        if len(p) < 2:
            continue
        w = p[0]
        if not (2 <= len(w) <= 4) or not all(cjk(c) for c in w):
            continue
        try:
            fr = int(p[1])
        except ValueError:
            continue
        if fr < MINFREQ:
            continue
        words.append((w, fr))

words.sort(key=lambda x: -x[1])
words = words[:LIMIT]
words = sorted(set(w for w, _ in words))

with open(OUT, 'w', encoding='utf-8') as f:
    f.write('/* 自动生成，勿手改：src/gen_lex.py 从 jieba 词典抽取的 %d 个中文词 */\n' % len(words))
    f.write('static const char *const LEX[] = {\n')
    for i, w in enumerate(words):
        f.write('"%s",' % w)
        if i % 12 == 11:
            f.write('\n')
    f.write('\n};\n')
    f.write('enum { LEX_N = %d };\n' % len(words))
print('lexicon.h:', len(words), 'words')
