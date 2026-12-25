#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# BearWeb Live SDK — Python ctypes 调用示例
# Copyright (c) 2026 BearSearch
# SPDX-License-Identifier: MIT
# 完整许可见随包 LICENSE；可自由使用、修改、合并、再分发。
"""通过 ctypes 调用 libbearlive.so（不依赖索引，纯实时检索）

    python3 live_so.py 苹果
    python3 live_so.py "大模型 推理" -n 5
"""
import ctypes, sys, time, os

HERE = os.path.dirname(os.path.abspath(__file__))


class BLRItem(ctypes.Structure):
    _fields_ = [
        ("title",   ctypes.c_char * 256),
        ("url",     ctypes.c_char * 768),
        ("site",    ctypes.c_char * 64),
        ("date",    ctypes.c_char * 16),
        ("snippet", ctypes.c_char * 640),
        ("score",   ctypes.c_int),
    ]


class BLResult(ctypes.Structure):
    _fields_ = [
        ("n",        ctypes.c_int),
        ("matched",  ctypes.c_int),
        ("feeds",    ctypes.c_int),
        ("docs",     ctypes.c_int),
        ("feeds_ok", ctypes.c_int),
        ("feed_ms",  ctypes.c_long),
        ("ms",       ctypes.c_long),
        ("items",    ctypes.POINTER(BLRItem)),
    ]


def load(path=None):
    # 脚本放在 legacy/ 下，.so 在上一层
    cand = [os.path.join(HERE, "libbearlive.so"), os.path.join(os.path.dirname(HERE), "libbearlive.so")]
    lib = ctypes.CDLL(path or next((c for c in cand if os.path.exists(c)), cand[0]))
    lib.bear_live_search.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_int,
                                     ctypes.POINTER(BLResult)]
    lib.bear_live_search.restype = ctypes.c_int
    lib.bear_live_free.argtypes = [ctypes.POINTER(BLResult)]
    lib.bear_live_free.restype = None
    lib.bear_live_version.restype = ctypes.c_char_p
    lib.bear_live_set_feeds.argtypes = [ctypes.c_char_p]
    lib.bear_live_set_feeds.restype = ctypes.c_int
    return lib


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    n = 10
    if "-n" in sys.argv:
        n = int(sys.argv[sys.argv.index("-n") + 1])
    fetch = 0
    if "--fetch" in sys.argv:
        fetch = int(sys.argv[sys.argv.index("--fetch") + 1])
    if not args:
        print("用法: python3 live_so.py 关键词 [-n 10] [--fetch N]")
        return
    q = args[0].encode()

    lib = load()
    r = BLResult()
    t = time.time()
    rc = lib.bear_live_search(q, n, fetch, ctypes.byref(r))
    wall = int((time.time() - t) * 1000)
    if rc != 0:
        print("检索失败")
        return
    print("libbearlive %s｜「%s」%d 条（%d 源 / %d 条内容，库内计时 %d ms，含进程调用的墙钟 %d ms）\n"
          % (lib.bear_live_version().decode(), args[0], r.matched, r.feeds, r.docs, r.ms, wall))
    for i in range(r.n):
        it = r.items[i]
        print("%2d. %s" % (i + 1, it.title.decode("utf-8", "replace")))
        print("    %s  %s" % (it.site.decode(), it.date.decode()))
        print("    %s" % it.url.decode())
        if it.snippet[0:1]:
            print("    %s" % it.snippet.decode("utf-8", "replace"))
        print()
    lib.bear_live_free(ctypes.byref(r))


if __name__ == "__main__":
    main()