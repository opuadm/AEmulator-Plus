#!/usr/bin/env python3
"""Added for AEmulator Plus (2026-11-29): getpeername() of a connected AF_UNIX socket answered with the HOST path.

Android 17's native zygote (zygote_next) reads the peer of every connected socket it inherited and checks it against its
allowlist of guest paths; fd 4 (libstatssocket's dgram socket to /dev/socket/statsdw) came back as
<files>/images/<id>/root/dev/socket/statsdw, so the check failed ("Connected socket is not allowlisted") and the process exited
with code 1, every time system_server started a child zygote (Chrome / WebView / app zygotes). getsockname() was already
translated; this does the same for getpeername() (arm64 syscall 205), through the same helper.
"""
import glob, re, sys

HELPER = '''// Added for AEmulator Plus (2026-11-29): the address getsockname()/getpeername() returned, as the guest wrote it
// (a service's <name>.sock in the run directory is /dev/socket/<name>; any other host path is made a guest path)
static void sockaddr_to_guest(struct sockaddr_un *sa, u32 *lenp) {
    u64 l = sa->family == 1 && sa->path[0] ? slen(sa->path) : 0;
    if (l > 5 && seq(sa->path + l - 5, ".sock")) {
        u64 b = l - 5; while (b && sa->path[b - 1] != '/') b--;
        char name[64]; u64 nl = l - 5 - b;
        if (nl < sizeof name) {
            memcpy(name, sa->path + b, nl); name[nl] = 0;
            memcpy(sa->path, "/dev/socket/", 12); memcpy(sa->path + 12, name, nl + 1);
            *lenp = (u32)(2 + 12 + nl + 1);
        }
    } else if (l) {
        unxl(sa->path);
        *lenp = (u32)(2 + slen(sa->path) + 1);
    }
}

'''
OLD = re.compile(r'''        long r = S3\(nr, a\[0\], a\[1\], a\[2\]\);
        if \(r == 0 && a\[1\] && a\[2\] && \*\(u32 \*\)a\[2\] > 2\) \{
            // a service's socket lives.*?
            \}
        \}
        return r;
    \}
''', re.S)
NEW = '''        long r = S3(nr, a[0], a[1], a[2]);
        if (r == 0 && a[1] && a[2] && *(u32 *)a[2] > 2) sockaddr_to_guest((struct sockaddr_un *)a[1], (u32 *)a[2]);
        return r;
    }
    case NR_getpeername: {
        long r = S3(nr, a[0], a[1], a[2]);
        if (r == 0 && a[1] && a[2] && *(u32 *)a[2] > 2) sockaddr_to_guest((struct sockaddr_un *)a[1], (u32 *)a[2]);
        return r;
    }
'''
for path in sorted(glob.glob("native/guest64/[0-9]*/run64.c")):
    s = open(path).read()
    if "NR_getpeername" in s or "case NR_getsockname: {" not in s:
        continue
    s, n = OLD.subn(NEW, s, count=1)
    if n != 1:
        print(path, ": getsockname body not recognised"); continue
    s = s.replace("NR_getsockname = 204,", "NR_getsockname = 204, NR_getpeername = 205,", 1)
    s = s.replace("NR_sendmsg, NR_getsockname, NR_socket,", "NR_sendmsg, NR_getsockname, NR_getpeername, NR_socket,", 1)
    i = s.index("static long unix_addr(")
    i = s.rfind("\n\n", 0, i) + 2 if s.rfind("\n\n", 0, i) != -1 else i
    s = s[:i] + HELPER + s[i:]
    open(path, "w").write(s)
    print("patched", path)
