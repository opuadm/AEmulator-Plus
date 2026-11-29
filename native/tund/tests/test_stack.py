#!/usr/bin/env python3
"""End-to-end test of the stack engine. Plays the runner (TUNSETIFF + address), the guest's apps (connections to the doors)
   and the far side of a VPN (a small TCP/DNS host that sits behind the tunnel and checks every checksum tund sends).
   usage: python3 test_stack.py <path-to-tund>"""
import os, random, socket, struct, subprocess, sys, tempfile, threading, time

TUND = sys.argv[1] if len(sys.argv) > 1 else "/tmp/tund"
MAGIC, VER = 0x4e544541, 1
REQ = struct.Struct("<IHHIII16s"); REP = struct.Struct("<IHHiII16s"); CFG = struct.Struct("<IHHII16s")
TUN_ADDR = socket.inet_aton("10.8.0.2"); REMOTE = socket.inet_aton("93.184.216.34"); RESOLVER = socket.inet_aton("10.8.0.1")

def csum(b, acc=0):
    if len(b) % 2: b += b"\0"
    for i in range(0, len(b), 2): acc += (b[i] << 8) | b[i + 1]
    while acc >> 16: acc = (acc & 0xffff) + (acc >> 16)
    return ~acc & 0xffff

def ip_build(src, dst, proto, payload):
    h = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), random.randrange(65536), 0x4000, 64, proto, 0, src, dst)
    return h[:10] + struct.pack("!H", csum(h)) + h[12:] + payload

def tcp_build(src, dst, sport, dport, seq, ack, flags, data=b"", mss=None):
    opts = struct.pack("!BBH", 2, 4, mss) if mss else b""
    hdr = struct.pack("!HHIIBBHHH", sport, dport, seq & 0xffffffff, ack & 0xffffffff, ((20 + len(opts)) // 4) << 4, flags, 65535, 0, 0) + opts
    seg = hdr + data
    c = csum(src + dst + struct.pack("!BBH", 0, 6, len(seg)) + seg)
    return ip_build(src, dst, 6, seg[:16] + struct.pack("!H", c) + seg[18:])

class Remote(threading.Thread):
    """the far side: a TCP echo host at REMOTE:80 and a DNS answerer at RESOLVER:53, behind the tunnel"""
    def __init__(self, sock):
        super().__init__(daemon=True); self.s = sock; self.conns = {}; self.errors = []; self.drop_first_data = False
        self.dropped = 0; self.rst_ports = set(); self.seen_syn = 0; self.stop = False; self.fin_seen = 0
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
        if csum(p[:20]) != 0: self.errors.append("bad IP checksum"); return
        proto, src, dst = p[9], p[12:16], p[16:20]; l4 = p[20:struct.unpack("!H", p[2:4])[0]]
        if csum(src + dst + struct.pack("!BBH", 0, proto, len(l4)) + l4) != 0 and not (proto == 17 and l4[6:8] == b"\0\0"):
            self.errors.append("bad L4 checksum proto %d" % proto); return
        if proto == 17:
            sport, dport, ln = struct.unpack("!HHH", l4[:6]); q = l4[8:]
            if dport == 53 and dst == RESOLVER:
                a = bytearray(q); a[2] |= 0x80; a += b"ANSWER"
                u = struct.pack("!HHHH", 53, sport, 8 + len(a), 0) + bytes(a)
                c = csum(RESOLVER + src + struct.pack("!BBH", 0, 17, len(u)) + u) or 0xffff
                self.send(ip_build(RESOLVER, src, 17, u[:6] + struct.pack("!H", c) + u[8:]))
            return
        sport, dport, seq, ack, off, fl = struct.unpack("!HHIIBB", l4[:14]); off = (off >> 4) * 4; data = l4[off:]
        key = sport
        if fl & 2:                                              # SYN
            self.seen_syn += 1
            if dport in self.rst_ports:
                self.send(tcp_build(dst, src, dport, sport, 0, seq + 1, 0x14)); return
            c = self.conns.get(key)
            if not c: c = self.conns[key] = dict(rcv=seq + 1, snd=random.randrange(2**32), sport=dport)
            self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x12, mss=1360)); c["snd"] += 1
            return
        c = self.conns.get(key)
        if not c: self.errors.append("segment for unknown connection"); return
        if data:
            if self.drop_first_data and not self.dropped: self.dropped = 1; return        # a lost segment: tund must retransmit it
            if seq != c["rcv"]: self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x10)); return
            c["rcv"] += len(data)
            self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x10))
            for i in range(0, len(data), 1360):                 # echo it
                seg = data[i:i + 1360]
                self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x18, seg)); c["snd"] += len(seg)
        if fl & 1 and seq + len(data) == c["rcv"]:              # FIN: acknowledge it and close our side
            self.fin_seen += 1
            c["rcv"] += 1
            self.send(tcp_build(dst, src, dport, sport, c["snd"], c["rcv"], 0x11)); c["snd"] += 1

def attach(path):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET); s.connect(path)
    s.send(REQ.pack(MAGIC, VER, 1, 0x1001, 10061, os.getpid(), b"tun%d"))
    _, _, _, err, mtu, idx, nm = REP.unpack(s.recv(256)); assert err == 0
    assert nm[len(nm.split(b"\0")[0]):].strip(b"\0") == b"", "garbage after the name"
    return s, nm.split(b"\0")[0].decode()

def cfg(path, name, op, value):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET); s.connect(path)
    s.send(CFG.pack(MAGIC, VER, 3, op, value, name.encode()))
    err = REP.unpack(s.recv(256))[3]; s.close(); return err

def door_conn(port, host=REMOTE, dport=80, fam=4):
    c = socket.create_connection(("127.0.0.1", port), timeout=15)
    hdr = b"AEHD" + bytes([1, fam]) + struct.pack("!H", dport) + (host + b"\0" * 12 if fam == 4 else b"\x20\x01" + b"\0" * 14) + b"\0" * 4
    c.send(hdr); return c

def recv_all(c, n):
    buf = b""
    while len(buf) < n:
        d = c.recv(65536)
        if not d: break
        buf += d
    return buf

def closed(c, t=5):
    """True when the peer ended or reset the connection"""
    c.settimeout(t)
    try: return c.recv(10) == b""
    except ConnectionResetError: return True

def wait_for(cond, t=5):
    end = time.time() + t
    while time.time() < end:
        if cond(): return True
        time.sleep(0.05)
    return False

def main():
    d = tempfile.mkdtemp(); path = os.path.join(d, "tund.sock"); flag = os.path.join(d, "capture.flag"); ports = os.path.join(d, "ports")
    p = subprocess.Popen([TUND, "-e", "stack", "--dns", "10.8.0.1", "--flag", flag, "--ports", ports, path], stderr=subprocess.PIPE)
    remote = None
    try:
        assert wait_for(lambda: os.path.exists(ports)), "no ports file"
        door, dns = map(int, open(ports).read().split())
        assert not os.path.exists(flag)
        assert closed(door_conn(door), 3)                       # no tunnel yet: the door refuses
        print("ok  started; no capture flag without a tunnel; door refuses without a tunnel")

        tun, name = attach(path); assert name == "tun0"
        assert not os.path.exists(flag)                         # attached but no address yet
        assert cfg(path, name, 1, struct.unpack("<I", TUN_ADDR)[0]) == 0 and cfg(path, name, 2, 1400) == 0
        assert wait_for(lambda: os.path.exists(flag)), "flag not raised"
        assert cfg(path, "nosuch0", 1, 1) == 19                 # ENODEV
        print("ok  address configured -> capture flag raised; unknown interface refused")
        remote = Remote(tun); remote.start()

        c = door_conn(door); c.send(b"hello through the tunnel"); got = recv_all(c, 24)
        assert got == b"hello through the tunnel", got
        print("ok  small TCP exchange through the tunnel (handshake, data, ACKs, checksums)")
        c.shutdown(socket.SHUT_WR); assert c.recv(10) == b""; c.close()
        assert wait_for(lambda: remote.fin_seen >= 1)
        print("ok  guest close -> FIN to the far side, far side's FIN -> EOF for the guest")

        blob = os.urandom(300_000); c = door_conn(door)
        t = threading.Thread(target=lambda: c.sendall(blob)); t.start()
        got = recv_all(c, len(blob)); t.join()
        assert got == blob, (len(got), len(blob))
        c.close()
        print("ok  300 KB echoed intact (MSS 1360, windowing)")

        remote.drop_first_data = True; remote.dropped = 0; c = door_conn(door); c.send(b"x" * 5000); t0 = time.time()
        got = recv_all(c, 5000); assert got == b"x" * 5000 and remote.dropped == 1
        print("ok  a lost segment is retransmitted (%.1fs)" % (time.time() - t0)); c.close()

        remote.rst_ports.add(9999); assert closed(door_conn(door, dport=9999))
        print("ok  far side refuses (RST) -> guest connection ends")

        assert closed(door_conn(door, fam=6))
        print("ok  IPv6 destination refused (fails closed)")

        q = door_dns = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); q.settimeout(5)
        query = b"\x12\x34\x01\x00\x00\x01\x00\x00\x00\x00\x00\x00\x03www\x07example\x03com\x00\x00\x01\x00\x01"
        q.sendto(query, ("127.0.0.1", dns)); ans, _ = q.recvfrom(2048)
        assert ans[:2] == b"\x12\x34" and ans[2] & 0x80 and ans.endswith(b"ANSWER")
        print("ok  DNS query answered through the tunnel")

        assert not remote.errors, remote.errors
        print("ok  every IP and TCP/UDP checksum tund produced was valid")

        c = door_conn(door); c.send(b"abc"); assert recv_all(c, 3) == b"abc"
        tun.close()                                             # the VPN goes away: flag drops, flows end
        assert wait_for(lambda: not os.path.exists(flag)), "flag not removed"
        assert closed(c)
        print("ok  tunnel closed -> capture flag removed, open connections reset")
        assert closed(door_conn(door))
        print("ok  no tunnel -> new door connections are refused")
    finally:
        if remote: remote.stop = True
        p.terminate(); err = p.communicate(timeout=5)[1].decode()
    assert not os.path.exists(flag)
    print("ALL PASSED")
main()
