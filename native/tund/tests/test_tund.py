#!/usr/bin/env python3
"""Runs tund on the build machine and plays both sides: the runner (open + TUNSETIFF) and the VPN app (read/write packets).
   usage: python3 test_tund.py <path-to-tund>"""
import os, socket, struct, subprocess, sys, tempfile, time

TUND = sys.argv[1] if len(sys.argv) > 1 else "/tmp/tund"
MAGIC, VER = 0x4e544541, 1
IFF_TUN, IFF_TAP, IFF_NO_PI = 1, 2, 0x1000
REQ = struct.Struct("<IHHIII16s"); REP = struct.Struct("<IHHiII16s")

def ipv4(src, dst, proto=1, payload=b"\x08\x00\x00\x00\x00\x00\x00\x00"):
    tl = 20 + len(payload)
    h = struct.pack("!BBHHHBBH4s4s", 0x45, 0, tl, 1, 0, 64, proto, 0, socket.inet_aton(src), socket.inet_aton(dst))
    return h + payload

def attach(path, flags=IFF_TUN | IFF_NO_PI, name=b""):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET); s.connect(path)
    s.send(REQ.pack(MAGIC, VER, 1, flags, 10061, os.getpid(), name))
    m, v, t, err, mtu, idx, nm = REP.unpack(s.recv(256))
    assert m == MAGIC and t == 2
    assert nm[len(nm.split(b"\0")[0]):].strip(b"\0") == b"", "garbage after the name"
    return s, err, mtu, idx, nm.split(b"\0")[0].decode()

def main():
    d = tempfile.mkdtemp(); path = os.path.join(d, "tund.sock")
    p = subprocess.Popen([TUND, "-e", "reflect", path], stderr=subprocess.PIPE)
    try:
        for _ in range(50):
            if os.path.exists(path): break
            time.sleep(0.05)
        else: raise SystemExit("FAIL: no socket")

        a, err, mtu, idx, name = attach(path)
        assert (err, name, mtu) == (0, "tun0", 1500), (err, name, mtu)
        b, err, _, idx2, name2 = attach(path)
        assert (err, name2) == (0, "tun1") and idx2 != idx
        print("ok  names: tun0, tun1")

        pkt = ipv4("10.0.0.2", "1.1.1.1")
        a.send(pkt); assert a.recv(70000) == pkt
        print("ok  reflect without packet information")

        c, err, *_ = attach(path, IFF_TUN, b"")             # packet information on: 4 byte header both ways
        assert err == 0
        c.send(b"\0\0\x08\x00" + pkt); got = c.recv(70000)
        assert got == b"\0\0\x08\x00" + pkt, got[:8]
        print("ok  packet information header stripped and re-added")

        _, err, *_ = attach(path, IFF_TAP); assert err == 22
        _, err, *_ = attach(path, 0); assert err == 22
        print("ok  TAP / no type refused (EINVAL)")

        e, err, _, _, nm = attach(path, IFF_TUN | IFF_NO_PI, b"wg0"); assert (err, nm) == (0, "wg0")
        _, err, *_ = attach(path, IFF_TUN | IFF_NO_PI, b"wg0"); assert err == 16
        print("ok  explicit name, second user gets EBUSY")
        _, err, *_ = attach(path, IFF_TUN, b"bad name!"); assert err == 22
        print("ok  bad name refused")

        a.send(b"\x45\x00"); a.send(b"garbage-not-ip-garbage-not-ip")   # malformed: dropped, no crash, no echo
        a.send(pkt); assert a.recv(70000) == pkt
        print("ok  malformed packets dropped")

        a.close(); time.sleep(0.2)
        f, err, _, _, nm = attach(path); assert (err, nm) == (0, "tun0")   # the freed name is reused
        print("ok  name reused after close")

        g = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET); g.connect(path); g.send(b"junk")
        time.sleep(0.2); assert g.recv(10) == b""
        print("ok  bad hello drops the connection")
    finally:
        p.terminate(); out = p.communicate(timeout=5)[1].decode()
    assert "WARNING" in out, out
    print("ok  daemon warns that traffic is not being routed")
    print("ALL PASSED")
main()
