#!/usr/bin/env python3
# Added for AEmulator Plus (2026-11-29): applies the emulated-VPN hooks (the ten edits made to native/guest64/37/run64.c) to
# the runner of another API level, by anchor lines rather than line numbers. Usage: port_tunemu.py <tag> [<tag>...]
# Idempotent (a file that already has the hooks is skipped); stops with an error if an anchor is missing or not unique.
import re, sys, os
HERE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "native", "guest64")
MARK = "Added for AEmulator Plus (2026-11-28)"

def once(s, pat, what, flags=0):
    n = len(re.findall(pat, s, flags))
    if n != 1: raise SystemExit(f"anchor '{what}' matched {n} times (need 1)")

def port(tag):
    path = os.path.join(HERE, tag, "run64.c")
    s = open(path, encoding="utf-8").read()
    if "tunemu.h" in s: print(tag, "already ported"); return
    # 1. declarations (after the g_uid/g_gid line)
    pat = r"(?m)^static int g_uid, g_gid;[^\n]*\n"; once(s, pat, "g_uid decl")
    s = re.sub(pat, lambda m: m.group(0) +
        f"// {MARK}: the emulated TUN hub's socket (AEMU64_TUND), see tunemu.h. Empty: no emulated TUN.\n"
        "#define TUN_SOCK_DECLARED\nstatic char g_tunsock[108];\n"
        "static char g_tunflag[300];      // AEMU64_TUNFLAG: while this host file exists, the guest's connections go through the tunnel (tunemu.h)\n"
        "static char g_tunexempt[80];     // AEMU64_TUNEXEMPT: guest uids whose sockets are never captured\n", s, 1)
    # 2. environment handed to a child (exec)
    old = 'e_f[] = "AEMU64_F=1";'; once(s, re.escape(old), "e_f decl")
    s = s.replace(old, 'e_f[] = "AEMU64_F=1", e_tund[140], e_tunflag[330], e_tunex[100];', 1)
    pat = r"(?m)^    if \(g_vndbsock\[0\]\) \{ memcpy\(e_vndbinder[^\n]*\n"; once(s, pat, "exec env vndbinder")
    s = re.sub(pat, lambda m: m.group(0) +
        '    if (g_tunsock[0]) { memcpy(e_tund, "AEMU64_TUND=", 12); memcpy(e_tund + 12, g_tunsock, slen(g_tunsock) + 1); *a++ = e_tund; }\n'
        '    if (g_tunflag[0]) { memcpy(e_tunflag, "AEMU64_TUNFLAG=", 15); memcpy(e_tunflag + 15, g_tunflag, slen(g_tunflag) + 1); *a++ = e_tunflag; }\n'
        '    if (g_tunexempt[0]) { memcpy(e_tunex, "AEMU64_TUNEXEMPT=", 17); memcpy(e_tunex + 17, g_tunexempt, slen(g_tunexempt) + 1); *a++ = e_tunex; }\n', s, 1)
    # 3. include
    pat = r'(?m)^#include "\.\./vmount\.h"\n'; once(s, pat, "vmount include")
    s = re.sub(pat, lambda m: m.group(0) + f'#include "../tunemu.h"          // {MARK}: emulated /dev/net/tun\n', s, 1)
    # 4. open
    pat = r"(?m)^[^\n]*return binder_open\(a\[2\], P\(1\)\);\n"; once(s, pat, "binder_open")
    s = re.sub(pat, lambda m: m.group(0) + f"                if (tun_is_node(P(1))) return tun_open(a[2]);     // {MARK}: see tunemu.h\n", s, 1)
    # 5. connect
    old = "if (nr == NR_connect) { long hr = nh_connect(a[0], (const void *)a[1], (u64)a[2]); if (hr != NH_PASS) return hr; }   // HTTP debugger"
    once(s, re.escape(old), "nh_connect")
    s = s.replace(old, "if (nr == NR_connect) { long hr = g_tunflag[0] ? tun_connect(a[0], (const void *)a[1], (u64)a[2]) : nh_connect(a[0], (const void *)a[1], (u64)a[2]); if (hr != NH_PASS) return hr; }   // HTTP debugger / emulated VPN capture (tunemu.h)", 1)
    # 6. ioctl
    pat = r"(?m)^    case NR_ioctl:\n"; once(s, pat, "case NR_ioctl")
    s = re.sub(pat, lambda m: m.group(0) + f"        {{ long tr; if (g_tunsock[0] && tun_ioctl((int)a[0], (u32)a[1], (u64)a[2], &tr)) return tr; }}   // {MARK}: see tunemu.h\n", s, 1)
    # 7. SO_MARK
    pat = r"(?m)^        if \(r < 0 && a\[1\] == 1 && a\[2\] == 36\) return 0;[^\n]*SO_MARK[^\n]*\n"; once(s, pat, "SO_MARK")
    s = re.sub(pat, lambda m: "        if (a[1] == 1 && a[2] == 36) tun_note_mark(a[0], (const void *)a[3], (long)a[4]);   // emulated VPN: remember protect() (tunemu.h)\n" + m.group(0), s, 1)
    # 8. sendto
    old = "{ long hr = nh_sendto(a); if (hr != NH_PASS) return hr; }   // HTTP debugger: DNS"
    once(s, re.escape(old), "nh_sendto")
    s = s.replace(old, "{ long hr = g_tunflag[0] ? tun_sendto(a) : nh_sendto(a); if (hr != NH_PASS) return hr; }   // HTTP debugger: DNS / emulated VPN capture", 1)
    # 9. sendmsg: before the plain send_retry that ends case NR_sendmsg
    pat = r"(?s)(    case NR_sendmsg: \{.*?\n)(        return send_retry\(nr, a\);\n    \}\n)"; once(s, pat, "case NR_sendmsg")
    s = re.sub(pat, lambda m: m.group(1) + "        if (g_tunflag[0]) { long hr = tun_sendmsg(a); if (hr != NH_PASS) return hr; }   // emulated VPN capture (tunemu.h)\n" + m.group(2), s, 1)
    # 10. env parse at start-up
    pat = r'(?m)^    if \(\(r = env_get\(envp, "AEMU64_VNDBINDER"\)\)[^\n]*\n'; once(s, pat, "env_get vndbinder")
    s = re.sub(pat, lambda m: m.group(0) +
        '    if ((r = env_get(envp, "AEMU64_TUND")) && slen(r) < sizeof g_tunsock) memcpy(g_tunsock, r, slen(r) + 1);\n'
        '    if ((r = env_get(envp, "AEMU64_TUNFLAG")) && slen(r) < sizeof g_tunflag) memcpy(g_tunflag, r, slen(r) + 1);\n'
        '    if ((r = env_get(envp, "AEMU64_TUNEXEMPT")) && slen(r) < sizeof g_tunexempt) memcpy(g_tunexempt, r, slen(r) + 1);\n', s, 1)
    open(path, "w", encoding="utf-8", newline="").write(s)
    print(tag, "ported")

for t in sys.argv[1:]: port(t)
