#!/usr/bin/env python3
"""Added for AEmulator Plus (2026-11-29): /proc/<pid>/status of a child that has not specialised yet.

Android 17's native zygote (zygote_next) answers a spawn request with the child's pid at once; the child then calls
setresuid(), which is where run64.c writes <root>/dev/.aemu-ids/<pid>. ActivityManager reads the uid of the new pid right away
(Process.getUidForPid) and, when it is not the one it asked for, kills the start ("Bad startResult PID n with actual UID 10592
(expected UID 90001)"): every Chrome / WebView sandboxed process that lost the race died, so WebView stayed broken. A missing ids
file of a process younger than one second is now waited for (up to 400 ms) before the real (phone) uid is shown."""
import glob
HELP = '''// Added for AEmulator Plus (2026-11-29): a process started less than a second ago (stat field 22 against /proc/uptime, 100 Hz)
static int young_pid(long pid) {
    char p[40], d[24], b[1024];
    memcpy(p, "/proc/", 6); char *n = utoa((u64)pid, d + sizeof d); u64 o = 6; memcpy(p + o, n, slen(n)); o += slen(n); memcpy(p + o, "/stat", 6);
    long fd = S4(NR_openat, AT_FDCWD, p, 02000000, 0);
    if (fd < 0) return 0;
    long r = S3(NR_read, fd, b, sizeof b - 1); S1(NR_close, fd);
    if (r <= 0) return 0;
    b[r] = 0;
    char *q = b + r; while (q > b && *q != ')') q--;
    if (*q != ')') return 0;
    int field = 2;
    for (q++; *q; q++) if (*q == ' ' && ++field == 22) { q++; break; }
    if (field != 22) return 0;
    u64 start = atou(q);
    fd = S4(NR_openat, AT_FDCWD, "/proc/uptime", 02000000, 0);
    if (fd < 0) return 0;
    r = S3(NR_read, fd, b, 63); S1(NR_close, fd);
    if (r <= 0) return 0;
    b[r] = 0;
    u64 up = atou(b) * 100; char *f = b; while (*f && *f != '.') f++;
    if (*f == '.' && f[1] >= '0' && f[1] <= '9' && f[2] >= '0' && f[2] <= '9') up += (u64)((f[1] - '0') * 10 + (f[2] - '0'));
    return up >= start && up - start < 100;
}

'''
OLD = '''    long fd = S4(NR_openat, AT_FDCWD, p, 02000000, 0);
    if (fd < 0) return -1;
    long n = S3(NR_read, fd, t, sizeof t - 1); S1(NR_close, fd);
    if (n <= 0) return -1;
    t[n] = 0;
    u64 id[2]'''
NEW = '''    long fd = S4(NR_openat, AT_FDCWD, p, 02000000, 0);
    if (fd < 0 && young_pid((long)atou(path + 6))) {        // a forked child that has not called setresuid() yet: wait for its ids
        for (int i = 0; i < 40 && fd < 0; i++) {
            struct { long s, ns; } ts = { 0, 10000000 };      // 10 ms
            S2(101 /* nanosleep */, &ts, 0);
            fd = S4(NR_openat, AT_FDCWD, p, 02000000, 0);
        }
    }
    if (fd < 0) return -1;
    long n = S3(NR_read, fd, t, sizeof t - 1); S1(NR_close, fd);
    if (n <= 0) return -1;
    t[n] = 0;
    u64 id[2]'''
for path in sorted(glob.glob("native/guest64/[0-9]*/run64.c")):
    s = open(path).read()
    if "young_pid" in s or OLD not in s: continue
    i = s.index("// in and out: PATH_MAX each\nstatic long status_open(")
    s = s[:i] + HELP + s[i:]
    s = s.replace(OLD, NEW, 1)
    open(path, "w").write(s); print("patched", path)
