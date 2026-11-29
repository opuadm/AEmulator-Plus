#!/bin/sh
# sh sigsys_stack_test.sh <api> [OLD|NOSWAP]   (pip install ziglang; qemu-aarch64 or an arm64 machine)
set -eu
API=${1:-37}; MODE=${2:-}
HERE=$(cd "$(dirname "$0")" && pwd)
ZIG=${ZIG:-python3 -m ziglang}
RUN=${RUN:-qemu-aarch64-static}
T=$(mktemp -d)
awk '/-- handler stacks$/{p=1} p{print} p&&/^static void on_sigsys/{o=1} o&&/^}/{exit}' "$HERE/../$API/run64.c" > "$T/handler_block.inc"
[ -s "$T/handler_block.inc" ] || { echo "handler block not found in $API/run64.c"; exit 2; }
DEF=""
[ "$MODE" = OLD ] && DEF="-DOLD=1"
if [ "$MODE" = NOSWAP ]; then sed -i 's/#define NR_sigaltstack 132/#define NR_sigaltstack 9999/' "$T/handler_block.inc"; fi
if [ "$MODE" = OLD ]; then sed -i 's/    long i = stk_get();/    long i = -1;/' "$T/handler_block.inc"; fi
cp "$HERE/sigsys_stack_test.c" "$T/"
$ZIG cc --target=aarch64-linux-musl -O1 -static -nostdlib -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -no-pie -w \
  $DEF -I"$T" -o "$T/t" "$HERE/../$API/start.S" "$T/sigsys_stack_test.c"
$RUN "$T/t"
