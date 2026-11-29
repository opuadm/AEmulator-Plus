#!/bin/sh
# Added for AEmulator Plus (2026-11-28): sh build.sh [outdir]   builds libtund64.so, the emulated TUN hub (an ordinary host
# program like binderd64: the app starts it from its native library directory). Same NDK lookup as native/guest64/build.sh.
cd "$(dirname "$0")" || exit 1
NDK=${NDK:-$ANDROID_NDK_HOME}
BIN="$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin"
[ -x "$BIN/clang" ] || BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
DIR=${1:-../../app/src/main/jniLibs/arm64-v8a}
"$BIN/clang" --target=aarch64-linux-android26 -O2 -Wall -Wextra -o "$DIR/libtund64.so" tund.c engines.c stack.c || exit 1
"$BIN/llvm-strip" "$DIR/libtund64.so" 2>/dev/null || true
echo "built $DIR/libtund64.so"
