#!/bin/sh
# Android 2.1's RenderScript order of events (objects made with no context, the context and the window later) on the real
# host.c over Mesa's llvmpipe.   sh run-rs.sh        (HAVE_IMPLICIT=0: build it against a guest.c without the implicit context)
set -eu
cd "$(dirname "$0")"
B=${TMPDIR:-/tmp}/aemu-gl-rs; mkdir -p "$B"
SOCK="$B/gl.sock"; rm -f "$SOCK"
W="-Wall -Wno-unused-function -Wno-unused-variable -Wno-int-conversion"
gcc -O1 -g -D_GNU_SOURCE "-DAEMU_GL_SOCKET=\"$SOCK\"" -I. -I.. -I../.. $W -include hostshim.h -o "$B/hostmain" hostmain.c -lEGL -lGLESv2 -lpthread
gcc -O1 -shared -fPIC -o "$B/libnativewindow.so" fake_nativewindow.c
IMP=-DHAVE_IMPLICIT; [ "${HAVE_IMPLICIT:-1}" = 0 ] && IMP=
gcc -O1 -g -D_GNU_SOURCE $IMP "-DAEMU_GL_SOCKET=\"$SOCK\"" -I. -I.. -I../.. $W -o "$B/rs-e2e" rs-nocontext-e2e.c -ldl -lpthread
LIBGL_ALWAYS_SOFTWARE=1 "$B/hostmain" "$SOCK" > "$B/host.log" 2>&1 < /dev/null &
HOST=$!
trap 'kill $HOST 2>/dev/null || true' EXIT
for i in $(seq 1 25); do [ -S "$SOCK" ] && break; sleep 0.2; done
timeout 120 env LD_LIBRARY_PATH="$B" "$B/rs-e2e"
