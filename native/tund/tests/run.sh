#!/bin/sh
# Builds tund and the runner-header harness for this machine (x86-64 or arm64 Linux, gcc) and runs the four tests.
set -e
cd "$(dirname "$0")/.."
T=$(mktemp -d)
gcc -O2 -Wall -Wextra -o "$T/tund" tund.c engines.c stack.c
python3 tests/test_tund.py "$T/tund"
python3 tests/test_stack.py "$T/tund"
python3 tests/test_stack6.py "$T/tund"

# the runner's redirect code, with its raw arm64 system calls mapped to libc's (the numbers differ per architecture)
python3 - "$T" <<'PY'
import re, sys
src = open("../common/aemu_nethook.h").read()
src = src.replace('#ifndef __aarch64__\n#error "aemu_nethook.h is for the arm64 runner"\n#endif\n', '')
a = src.index("static inline long nh_sc(")
b = src.index("enum { NH_fcntl")
shim = '''#include <sys/syscall.h>
#include <unistd.h>
static inline long nh_sc(long n, long a, long b, long c, long d, long e, long f) {
    long x = n == 25 ? SYS_fcntl : n == 203 ? SYS_connect : n == 206 ? SYS_sendto : n == 209 ? SYS_getsockopt : n == 73 ? SYS_ppoll : -1;
    long r = syscall(x, a, b, c, d, e, f);
    return r < 0 ? -(long)errno_get() : r;
}
'''
src = src[:a] + shim + src[b:]
src = src.replace("#include <sys/syscall.h>", "#include <errno.h>\nstatic int errno_get(void) { return errno; }\n#include <sys/syscall.h>", 1)
open(sys.argv[1] + "/nethook_portable.h", "w").write(src)
PY
gcc -O1 -Wall -Wextra -Wno-unused-function -Wno-missing-field-initializers -I"$T" -o "$T/harness" tests/harness.c
"$T/tund" -e stack --dns 10.8.0.1 --flag "$T/flag" --ports "$T/ports" "$T/s" 2>"$T/tund.log" &
P=$!
sleep 0.5
timeout 30 "$T/harness" "$T/s" "$T/ports" "$T/flag"; R=$?
kill $P 2>/dev/null || true
exit $R
