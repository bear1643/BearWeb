#!/bin/sh
set -e
cd "$(dirname "$0")"
CC=${CC:-gcc}
CFLAGS=${CFLAGS:--O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable}
if command -v python3 >/dev/null 2>&1; then
  python3 src/embed.py src/ui.html src/ui_html.h
  python3 src/embed.py src/mini_tpl.html src/mini_html.h MINI_HTML
fi
$CC $CFLAGS -o bearweb \
  src/main.c src/util.c src/url.c src/http.c src/html.c src/lex.c src/crawl.c src/update.c src/query.c src/serve.c src/export.c src/doctor.c src/dedupe.c src/rss.c src/syn.c src/near.c src/siteidx.c src/mini.c src/live.c src/sitemap.c \
  -lssl -lcrypto -lz -lpthread -lm
# 动态库：核心检索能力单独打一份，供 ctypes / JNI / 其他程序直接调用
$CC $CFLAGS -fPIC -shared -Wl,-soname,libbearlive.so -Wl,--version-script=src/bearlive.map -o libbearlive.so \
  src/live.c src/util.c src/url.c src/http.c src/html.c src/lex.c \
  -lssl -lcrypto -lz -lpthread -lm

echo "built: $(pwd)/bearweb"
echo "built: $(pwd)/libbearlive.so"
