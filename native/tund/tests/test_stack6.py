#!/usr/bin/env python3
"""End-to-end test of IPv6 and of UDP other than DNS in the stack engine (added 2026-11-29). Plays the runner (TUNSETIFF, address
   messages, the doors), the guest's apps, and the far side of a VPN that speaks both IP families and checks every checksum.
   usage: python3 test_stack6.py <path-to-tund>"""
import os, random, socket, struct, subprocess, sys, tempfile, threading, time

TUND = sys.argv[1] if len(sys.argv) > 1 else "/tmp/tund"
MAGIC, VER = 0x4e544541, 1
REQ = struct.Struct("<IHHIII16s"); REP = struct.Struct("<IHHiII16s"); CFG = struct.Struct("<IHHII16s"); CFG6 = struct.Struct("<IHHII16s16s")
A4 = socket.inet_aton("10.8.0.2"); R4 = socket.inet_aton("93.184.216.34"); DNS4 = socket.inet_aton("10.8.0.1")
A6 = socket.inet_pton(socket.AF_INET6, "fd00:8::2"); R6 = socket.inet_pton(socket.AF_INET6, "2001:db8::34"); DNS6 = socket.inet_pton(socket.AF_INET6, "fd00:8::53")
MTU = 1400

def csum(b, acc=0):
    if len(b) % 2: b += b"\0"
    for i in range(0, len(b), 2): acc += (b[i] << 8) | b[i + 1]
    while acc >> 16: acc = (acc & 0xffff) + (acc >> 16)
    return ~acc & 0xffff

def pseudo(src, dst, proto, ln):
    return src + dst + (struct.pack("!BBH", 0, proto, ln) if len(src) == 4 else struct.pack("!IBBBB", ln, 0, 0, 0, proto))

def ip_build(src, dst, proto, l4):
    if len(src) == 4:
        h = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(l4), random.randrange(65536), 0x4000, 64, proto, 0, src, dst)
        return h[:10] + struct.pack("!H", csum(h)) + h[12:] + l4
    return struct.pack("!IHBB16s16s", 0x60000000, len(l4), proto, 64, src, dst) + l4

def tcp_build(src, dst, sport, dport, seq, ack, flags, data=b"", mss=None):
    opts = struct.pack("!BBH", 2, 4, mss) if mss else b""
    hdr = struct.pack("!HHIIBBHHH", sport, dport, seq & 0xffffffff, ack & 0xffffffff, ((20 + len(opts)) // 4) << 4, flags, 65535, 0, 0) + opts
    seg = hdr + data
    c = csum(pseudo(src, dst, 6, len(seg)) + seg)
    return ip_build(src, dst, 6, seg[:16] + struct.pack("!H", c) + seg[18:])

def udp_build(src, dst, sport, dport, data):
    u = struct.pack("!HHHH", sport, dport, 8 + len(data), 0) + data
    c = csum(pseudo(src, dst, 17, len(u)) + u) or 0xffff
    return ip_build(src, dst, 17, u[:6] + struct.pack("!H", c) + u[8:])

class Remote(threading.Thread):
    """the far side, behind the tunnel, for both families: TCP echo on port 80, DNS at DNS4/DNS6 port 53, UDP echo on every other port"""
    def __init__(self, sock):
        super().__init__(daemon=True); self.s = sock; self.conns = {}; self.errors = []; self.stop = False
        self.udp = []                      # (ver, src address, sport, dst address, dport, payload) of every datagram that arrived
        self.dns = []                      # versions of the DNS queries seen
    def send(self, pkt): self.s.send(pkt)
    def run(self):
        self.s.settimeout(0.2)
        while not self.stop:
            try: p = self.s.recv(70000)
            except socket.timeout: continue
            except OSError: return
            try: self.handle(p)
            except Exception as e: self.errors.append(repr(e))
    def handle(self, p):
        ver = p[0] >> 4
        if ver == 4:
            if csum(p[:20]) != 0: self.errors.append("bad IP checksum"); return
            proto, src, dst = p[9], p[12:16], p[16:20]; l4 = p[20:struct.unpack("!H", p[2:4])[0]]
        else:
            nh, src, dst = p[6], p[8:24], p[24:40]; proto = nh; l4 = p[40:40 + struct.unpack("!H", p[4:6])[0]]
            if len(l4) != struct.unpack("!H", p[4:6])[0]: self.errors.append("v6 length mismatch"); return
        if csum(pseudo(src, dst, proto, len(l4)) + l4) != 0:
            self.errors.append("bad L4 checksum v%d proto %d" % (ver, proto)); return
        if proto == 17 and ver == 6 and l4[6:8] == b"\0\0": self.errors.append("v6 UDP checksum is zero"); return
        if proto == 17:
            sport, dport, ln = struct.unpack("!HHH", l4[:6]); q = l4[8:ln]
            if dport == 53:
                self.dns.append(ver)
                a = bytearray(q); a[2] |= 0x80; a += b"ANSWER"
                self.send(udp_build(dst, src, 53, sport, bytes(a)))
                return
            self.udp.append((ver, src, sport, dst, dport, q))
            if dport == 7999:                                    # answers from a port the guest never talked to
                self.send(udp_build(dst, src, 7002, sport, b"from the wrong port")); return
            self.send(udp_build(dst, src, dport, sport, b"echo:" + q))
            return
        sport, dport, seq, ack, off, fl = struct.unpack("!HHIIBB", l4[:14]); off = (off >> 4) * 4; data = l4[off:]
        key = (ver, src, sport)
        if fl & 2:                                               # SYN
            c = self.conns[key] = dict(rcv=seq + 1, snd=random.randrange(2**32))
            self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x12, mss=1360)); c["snd"] += 1
            return
        c = self.conns.get(key)
        if not c: self.errors.append("segment for unknown connection"); return
        if data:
            if seq != c["rcv"]: self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x10)); return
            c["rcv"] += len(data)
            self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x10))
            for i in range(0, len(data), 1200):
                seg = data[i:i + 1200]
                self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x18, seg)); c["snd"] += len(seg)
        if fl & 1 and seq + len(data) == c["rcv"]:
            c["rcv"] += 1
            self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x11)); c["snd"] += 1

def attach(path):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET); s.connect(path)
    s.send(REQ.pack(MAGIC, VER, 1, 0x1001, 10061, os.getpid(), b"tun%d"))
    _, _, _, err, mtu, idx, nm = REP.unpack(s.recv(256)); assert err == 0
    return s, nm.split(b"\0")[0].decode()

def cfg_msg(path, msg):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET); s.connect(path)
    s.send(msg); err = REP.unpack(s.recv(256))[3]; s.close(); return err
def cfg(path, name, op, value): return cfg_msg(path, CFG.pack(MAGIC, VER, 3, op, value, name.encode()))
def cfg6(path, name, addr, prefix=64, op=4): return cfg_msg(path, CFG6.pack(MAGIC, VER, 3, op, prefix, name.encode(), addr))

def door_conn(port, host, dport=80, fam=4):
    c = socket.create_connection(("127.0.0.1", port), timeout=15)
    c.send(b"AEHD" + bytes([1, fam]) + struct.pack("!H", dport) + host + b"\0" * (16 - len(host)) + b"\0" * 4); return c

def udp_hdr(host, dport, mode):
    return b"AEHU" + bytes([1, 4 if len(host) == 4 else 6]) + struct.pack("!H", dport) + host + b"\0" * (16 - len(host)) + bytes([mode, 0, 0, 0])

def recv_all(c, n):
    buf = b""
    while len(buf) < n:
        d = c.recv(65536)
        if not d: break
        buf += d
    return buf

def closed(c, t=5):
    c.settimeout(t)
    try: return c.recv(10) == b""
    except ConnectionResetError: return True

def wait_for(cond, t=5):
    end = time.time() + t
    while time.time() < end:
        if cond(): return True
        time.sleep(0.05)
    return False

def usock(timeout=3):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); s.settimeout(timeout); return s

def silent(s, t=0.7):
    s.settimeout(t)
    try: s.recvfrom(2048); return False
    except socket.timeout: return True

def main():
    d = tempfile.mkdtemp(); path = os.path.join(d, "tund.sock"); flag = os.path.join(d, "capture.flag"); ports = os.path.join(d, "ports")
    p = subprocess.Popen([TUND, "-e", "stack", "--dns", "10.8.0.1", "--dns6", "fd00:8::53", "--udp-idle", "1000", "--flag", flag, "--ports", ports, path], stderr=subprocess.PIPE)
    remote = None
    try:
        assert wait_for(lambda: os.path.exists(ports)); door, dns = map(int, open(ports).read().split())
        tun, name = attach(path); assert name == "tun0"

        # ---- the address messages --------------------------------------------------------------------------------------------
        assert cfg6(path, name, A6, 0) == 22 and cfg6(path, name, A6, 129) == 22                       # EINVAL: prefix out of range
        assert cfg6(path, name, b"\0" * 16) == 22 and cfg6(path, name, b"\xff\x02" + b"\0" * 13 + b"\1") == 22   # unspecified, multicast
        assert cfg6(path, "nosuch0", A6) == 19 and cfg6(path, name, A6, op=9) == 22                    # ENODEV, bad op
        assert not os.path.exists(flag)                                                                 # nothing valid yet
        ll = socket.inet_pton(socket.AF_INET6, "fe80::1")
        assert cfg6(path, name, ll) == 0 and wait_for(lambda: os.path.exists(flag))                     # a link-local one holds the place
        assert cfg6(path, name, A6) == 0                                                                # ... until a real one comes
        assert cfg6(path, name, socket.inet_pton(socket.AF_INET6, "fd00:9::7")) == 0                    # the first real one stays
        print("ok  IPv6 address messages: range/multicast/unknown checks, capture flag raised by an IPv6-only tunnel, first real address kept")
        remote = Remote(tun); remote.start()

        # ---- IPv6-only tunnel ------------------------------------------------------------------------------------------------
        assert closed(door_conn(door, R4, fam=4), 3)
        c = door_conn(door, R6, fam=6); c.send(b"hello over IPv6"); got = recv_all(c, 15); assert got == b"hello over IPv6", got
        blob = os.urandom(200_000)
        t = threading.Thread(target=lambda: c.sendall(blob)); t.start(); got = recv_all(c, len(blob)); t.join(); assert got == blob
        c.shutdown(socket.SHUT_WR); assert c.recv(10) == b""; c.close()
        print("ok  IPv6-only tunnel: an IPv4 destination is refused, an IPv6 TCP connection works (200 KB echoed), clean close")

        q = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); q.settimeout(5)
        query = b"\x12\x34\x01\x00\x00\x01\x00\x00\x00\x00\x00\x00\x03www\x07example\x03com\x00\x00\x01\x00\x01"
        q.sendto(query, ("127.0.0.1", dns)); ans, _ = q.recvfrom(2048)
        assert ans[:2] == b"\x12\x34" and ans.endswith(b"ANSWER") and remote.dns == [6]
        print("ok  DNS over an IPv6-only tunnel goes to the IPv6 resolver")

        # a datagram of an unregistered socket that is no DNS query must not be sent to the resolver
        n0 = len(remote.dns); q.sendto(b"\x00" * 40 + b"not a dns query at all", ("127.0.0.1", dns)); time.sleep(0.5)
        assert len(remote.dns) == n0
        print("ok  a datagram that is no DNS query is not forwarded to the resolver")

        # ---- UDP over IPv6, unconnected -----------------------------------------------------------------------------------------
        u = usock(); lp = []
        u.sendto(udp_hdr(R6, 7000, 0) + b"ping6", ("127.0.0.1", dns)); got, frm = u.recvfrom(2048)
        assert got == b"echo:ping6" and frm[1] == dns, (got, frm)
        u.sendto(udp_hdr(R6, 7001, 0) + b"other6", ("127.0.0.1", dns)); got, _ = u.recvfrom(2048); assert got == b"echo:other6"
        seen = [x for x in remote.udp if x[0] == 6]
        assert seen[0][1] == A6 and seen[0][5] == b"ping6" and seen[0][4] == 7000 and seen[1][4] == 7001
        assert seen[0][2] == seen[1][2], "one socket must keep one tunnel port"
        u2 = usock(); u2.sendto(udp_hdr(R6, 7000, 0) + b"x", ("127.0.0.1", dns)); u2.recvfrom(2048)
        assert [x for x in remote.udp if x[0] == 6][-1][2] != seen[0][2], "another socket must get another tunnel port"
        print("ok  UDP over IPv6 (unconnected sockets): echoed, source = the tunnel's IPv6 address, one tunnel port per socket")

        # full cone: an unconnected socket also hears a destination it never wrote to
        u.sendto(udp_hdr(R6, 7999, 0) + b"w", ("127.0.0.1", dns)); got, _ = u.recvfrom(2048); assert got == b"from the wrong port"
        print("ok  an unconnected socket hears replies from any port")

        # ---- the IPv4 address arrives; both families work -------------------------------------------------------------------------
        assert cfg(path, name, 1, struct.unpack("<I", A4)[0]) == 0 and cfg(path, name, 2, MTU) == 0
        c = door_conn(door, R4); c.send(b"v4 now"); assert recv_all(c, 6) == b"v4 now"; c.close()
        c = door_conn(door, R6, fam=6); c.send(b"v6 still"); assert recv_all(c, 8) == b"v6 still"; c.close()
        remote.dns.clear(); q.sendto(query, ("127.0.0.1", dns)); ans, _ = q.recvfrom(2048); assert remote.dns == [4]
        print("ok  with both addresses: TCP over each family, DNS prefers the IPv4 resolver")

        # ---- UDP over IPv4 ---------------------------------------------------------------------------------------------------------
        u = usock(); u.sendto(udp_hdr(R4, 3478, 0) + b"stun?", ("127.0.0.1", dns)); got, _ = u.recvfrom(2048); assert got == b"echo:stun?"
        s4 = [x for x in remote.udp if x[0] == 4][-1]; assert s4[1] == A4 and s4[3] == R4 and s4[4] == 3478
        print("ok  UDP over IPv4 (unconnected socket)")

        # connected socket: register, then plain datagrams; replies only from the destination
        c1 = usock(); c1.sendto(udp_hdr(R4, 7999, 1), ("127.0.0.1", dns)); time.sleep(0.2)
        c1.sendto(b"quic-ish", ("127.0.0.1", dns)); assert silent(c1), "a reply from another port must not reach a connected socket"
        c2 = usock(); c2.sendto(udp_hdr(R4, 4433, 1), ("127.0.0.1", dns)); time.sleep(0.2)
        c2.sendto(b"hello", ("127.0.0.1", dns)); got, _ = c2.recvfrom(2048); assert got == b"echo:hello"
        c2.sendto(b"again", ("127.0.0.1", dns)); got, _ = c2.recvfrom(2048); assert got == b"echo:again"
        c2.sendto(udp_hdr(R4, 4433, 1), ("127.0.0.1", dns)); time.sleep(0.2)                          # reconnect to the same peer
        c2.sendto(udp_hdr(R4, 4500, 1), ("127.0.0.1", dns)); time.sleep(0.2)                          # ... and to another
        c2.sendto(b"moved", ("127.0.0.1", dns)); got, _ = c2.recvfrom(2048); assert got == b"echo:moved"
        assert [x for x in remote.udp if x[5] == b"moved"][0][4] == 4500
        print("ok  UDP over IPv4 (connected sockets): plain datagrams follow the registration, only the peer's replies pass, reconnect moves it")

        c6 = usock(); c6.sendto(udp_hdr(R6, 4433, 1), ("127.0.0.1", dns)); time.sleep(0.2)
        c6.sendto(b"v6 connected", ("127.0.0.1", dns)); got, _ = c6.recvfrom(2048); assert got == b"echo:v6 connected"
        print("ok  UDP over IPv6 (connected socket)")

        # sizes: what fits the MTU passes, what does not is dropped (no fragmentation)
        big = usock(); fit = b"f" * (MTU - 28)
        big.sendto(udp_hdr(R4, 7000, 0) + fit, ("127.0.0.1", dns)); got, _ = big.recvfrom(4096)
        assert got == b"echo:" + fit and any(x[5] == fit for x in remote.udp)     # (the way back has no size limit of its own)
        n0 = len(remote.udp); big.sendto(udp_hdr(R4, 7000, 0) + b"f" * (MTU - 27), ("127.0.0.1", dns)); time.sleep(0.5)
        assert len(remote.udp) == n0
        n0 = len(remote.udp); big.sendto(udp_hdr(R6, 7000, 0) + b"g" * (MTU - 47), ("127.0.0.1", dns)); time.sleep(0.5)
        assert len(remote.udp) == n0
        print("ok  datagrams up to MTU-28 (IPv4) / MTU-48 (IPv6) pass, one byte more is dropped")

        # idle: an unconnected socket's flow is forgotten (this run: 1 s), a connected socket's is not
        idle = usock(); idle.sendto(udp_hdr(R4, 7000, 0) + b"first", ("127.0.0.1", dns)); idle.recvfrom(2048)
        lport = [x for x in remote.udp if x[5] == b"first"][0][2]
        time.sleep(2.5)
        remote.send(udp_build(R4, A4, 7000, lport, b"too late")); assert silent(idle), "the idle flow should be gone"
        c2.sendto(b"still", ("127.0.0.1", dns)); got, _ = c2.recvfrom(2048); assert got == b"echo:still"
        print("ok  an idle unconnected flow expires, a connected one does not")

        # the guest's socket that is not registered and sends junk: nothing reaches the tunnel
        n0 = len(remote.udp); j = usock(); j.sendto(b"\xde\xad\xbe\xef" * 20, ("127.0.0.1", dns)); time.sleep(0.5); assert len(remote.udp) == n0
        assert not remote.errors, remote.errors
        print("ok  every IPv4/IPv6 packet and checksum tund produced was valid; unregistered junk goes nowhere")

        tun.close()                                                                                  # the VPN goes away: everything is forgotten
        assert wait_for(lambda: not os.path.exists(flag))
        assert closed(door_conn(door, R6, fam=6))
        print("ok  tunnel closed -> flag removed, doors refuse")
    finally:
        if remote: remote.stop = True
        p.terminate(); err = p.communicate(timeout=5)[1].decode()
    print("ALL PASSED")
main()
