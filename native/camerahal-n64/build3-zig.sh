#!/bin/sh
# Camera HAL 3 of the native arm64 engine (camera_hal3.c) without the NDK: zig cc (LLVM), aarch64-linux-musl.
# Same output as build3.sh: sh build3-zig.sh <kernel tag> [camera_tags_NN.h]
# builds it into that kernel's guest files as system/lib64/hw and vendor/lib64/hw camera.default.so.
# Same idea as ../hwchal/build-zig64.sh: the libc/libdl imports are resolved against stand-in libraries that carry the LIBC
# version tag the guest's bionic expects (the file is the same either way: NEEDED libdl.so + libc.so, every import @LIBC);
# the stand-ins are not shipped. Kernel 37 is built without a vendor tag table, see build3.sh.
set -eu
TAG=${1:?usage: sh build3-zig.sh <kernel tag> [camera_tags_NN.h]}
ZIG=${ZIG:-python3 -m ziglang}
HERE=$(cd "$(dirname "$0")" && pwd)
VT=""
[ -n "${2:-}" ] && VT="-DCAM_VENDOR_TAGS=\"$2\""
if [ "$TAG" = 37 ]; then
    if [ -n "${2:-}" ]; then
        echo "build3-zig.sh: kernel 37 builds without a vendor tag table; CameraX on Android 17 GSI frameworks enumerates the HAL vendor keys and then fails their tag lookup (Aperture: Could not find tag for key 'xiaomi.hdr.hdrChecker'), so $2 is ignored; pass a different kernel tag or edit this check to override" >&2
    fi
    VT=""
fi
D="$HERE/../../app/src/main/assets/engines/n64-$TAG"
OUT="$D/system#lib64#hw#camera.default.so"
STUB=$(mktemp -d); trap 'rm -rf "$STUB"' EXIT
T="--target=aarch64-linux-musl -fPIC -shared -nostdlib -ffreestanding -fno-builtin"
for f in dlopen dlsym; do echo "void $f(void) {}"; done > "$STUB/dl.c"
for f in calloc socket connect write pthread_create shutdown pthread_join close free malloc read pthread_mutex_lock \
         pthread_mutex_unlock usleep clock_gettime; do echo "void $f(void) {}"; done > "$STUB/libc.c"
echo 'LIBC { global: dlopen; dlsym; };' > "$STUB/dl.map"
echo 'LIBC { global: calloc; socket; connect; write; pthread_create; shutdown; pthread_join; close; free; malloc; read; pthread_mutex_lock; pthread_mutex_unlock; usleep; clock_gettime; };' > "$STUB/libc.map"
$ZIG cc $T -Os -Wl,--version-script,"$STUB/dl.map" -Wl,-soname,libdl.so -o "$STUB/libdl_stub.so" "$STUB/dl.c"
$ZIG cc $T -Os -Wl,--version-script,"$STUB/libc.map" -Wl,-soname,libc.so -o "$STUB/libc_stub.so" "$STUB/libc.c"
# shellcheck disable=SC2086
$ZIG cc $T $VT -Os -fvisibility=hidden -fno-stack-protector -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables \
  -rtlib=none -Wl,-z,norelro -Wl,-z,now -Wl,-z,max-page-size=16384 -Wl,--build-id=none -Wl,--no-undefined -Wl,-s -Wl,-soname,camera.default.so \
  -L"$STUB" -o "$OUT" "$HERE/camera_hal3.c" -ldl_stub -lc_stub
if readelf -d "$OUT" | grep -qE 'libc_stub|libdl_stub'; then echo "error: NEEDED stand-in library" >&2; exit 1; fi
cp "$OUT" "$D/vendor#lib64#hw#camera.default.so"
ls -l "$OUT"
