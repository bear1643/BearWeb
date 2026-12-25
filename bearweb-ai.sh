#!/bin/sh
# BearWeb AI 索引库快捷入口
# 用法:
#   ./bearweb-ai.sh            打开网页版（前台运行，Ctrl-C 停止）
#   ./bearweb-ai.sh 大模型      命令行检索（离线，不联网）
#   ./bearweb-ai.sh stats       看索引规模
#   ./bearweb-ai.sh shell       交互式检索（索引只载入一次，连续查询更快）
set -e
cd "$(dirname "$0")"
DB=${BW_AI_DB:-$HOME/.bearweb-ai}
case "$1" in
  ""|serve)
    echo "BearWeb AI 索引： http://127.0.0.1:8092"
    exec ./bearweb serve --db "$DB" --port 8092
    ;;
  stats)
    exec ./bearweb stats --db "$DB"
    ;;
  shell)
    exec ./bearweb shell --db "$DB"
    ;;
  *)
    exec ./bearweb search --db "$DB" -n "${2:-10}" "$1"
    ;;
esac
