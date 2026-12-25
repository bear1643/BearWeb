#!/bin/sh
# 交叉编译 BearWeb libbearlive.so 到指定 Android ABI
# 用法: BW=<源码根> NDK=<NDK 根> sh build_so.sh <abi> <ndk-triple> <openssl-prefix> <out-dir>
set -e
ABI=$1
TRIPLE=$2
OSSL=$3
OUT=$4
NDK=${NDK:-$HOME/android-sdk/android-ndk-r27c}
BINDIR=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
CC=$BINDIR/$TRIPLE-clang
BW=${BW:-$(cd "$(dirname "$0")/.." && pwd)}
cd "$BW"

SRCS="src/live.c src/util.c src/url.c src/http.c src/html.c src/lex.c src/jni_bridge.c"
OBJS=""
mkdir -p "$OUT/obj-$ABI"
for s in $SRCS; do
  o="$OUT/obj-$ABI/$(basename $s .c).o"
  OBJS="$OBJS $o"
  $CC -O2 -fPIC -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
      -I src -I "$OSSL/include" \
      -c "$s" -o "$o"
done

$CC -fPIC -shared -Wl,-soname,libbearlive.so \
    -Wl,--version-script=src/bearlive.map \
    -o "$OUT/libbearlive.so" $OBJS \
    -L"$OSSL/lib" -lssl -lcrypto -lz -ldl -lm -pthread

echo "built $OUT/libbearlive.so"
