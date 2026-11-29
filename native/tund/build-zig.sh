#!/bin/sh
# Same as build.sh (libtund64.so only) but with zig cc instead of the NDK. Added for AEmulator Plus (2026-11-29).
#   pip install ziglang ; sh build-zig.sh [outdir]
# A static musl program: it needs nothing from the phone's libc, and the app starts it from its native library directory like binderd64.
set -eu
ZIG=${ZIG:-python3 -m ziglang}
HERE=$(cd "$(dirname "$0")" && pwd)
DIR=${1:-$HERE/../../app/src/main/jniLibs/arm64-v8a}
mkdir -p "$DIR"
cd "$HERE"
$ZIG cc --target=aarch64-linux-musl -O2 -static -Wall -Wextra -Wl,-s -Wl,--build-id=none \
  -o "$DIR/libtund64.so" tund.c engines.c stack.c
ls -l "$DIR/libtund64.so"
