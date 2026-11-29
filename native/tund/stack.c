/*
 * Added for AEmulator Plus (2026-11-28): the "stack" engine, the kernel side of the emulated tunnel.
 *
 * The runner redirects the guest's outgoing TCP connections to a loopback "door" with the destination the app really wanted
 * in front of the data (the 28 byte "AEHD" header of common/aemu_nethook.h), and its DNS queries to a UDP door. This engine
 * accepts them and plays the part of the kernel's TCP/IP stack towards the VPN app: each connection becomes a TCP client
 * in this process that sends real IP packets (SYN, data, ACK, FIN) into the tunnel and reads the replies the VPN app writes
 * back; DNS queries become UDP packets to the resolver, through the tunnel too.
 *
 * Other UDP (QUIC, WireGuard, STUN, NTP ...) comes in on the same UDP socket as DNS, behind a 28 byte "AEHU" header that names
 * the destination (tunproto.h); each guest socket becomes a flow with a tunnel-side port of its own and an idle timeout. IPv4 and
 * IPv6 are both carried, as far as the tunnel has an address of that family (the framework's address ioctls reach the hub as
 * TUN_CFG_ADDR / TUN_CFG_ADDR6).
 *
 * Deliberately small: no window scaling or SACK, go-back-N style retransmission, no congestion control beyond a fixed amount
 * in flight (the path is a tunnel on the same machine), out-of-order segments are dropped and re-asked for. A UDP datagram
 * that would not fit the tunnel's MTU is dropped (no fragmentation either way), nothing is carried for ICMP, and nothing
 * comes in unasked: a UDP flow starts with the guest's first datagram. The runner fails whatever is not carried closed.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "engine.h"
#include "tunproto.h"

#define MAX_FLOWS   256
#define SBUF        65536       /* bytes held per flow: sent but not acknowledged, plus read from the door but not sent */
#define MAX_INFLIGHT 32768
#define RWIN        65535
#define DOOR_HDR    28
#define DNS_SLOTS   64
#define UDP_SLOTS   256
#define UDP_IDLE_MS 120000ull   /* a UDP flow of a socket that is not connected, silent this long, is forgotten (a connected socket's stays: its
                                   plain datagrams carry nothing that could name the destination again) */

enum { F_HDR, F_SYN, F_EST };

struct flow {
    int used, st, dfd, watched;
    unsigned char hdr[DOOR_HDR]; unsigned hdr_got;
    int v6; unsigned char dst[16]; unsigned short dport, lport;   /* dst: 4 bytes of IPv4, or 16 of IPv6 */
    unsigned iss, snd_una, snd_nxt, rcv_nxt, peer_wnd, mss;
    unsigned char *sbuf; unsigned slen, sent;           /* sbuf[0..slen) starts at snd_una; sbuf[0..sent) has been sent */
    int fin_wanted, fin_sent, fin_acked, peer_fin, door_eof;
    int in_rec; unsigned recover;                       /* after a timeout: until `recover` is acknowledged, each ACK that moves forward resends the next segment */
    unsigned long long t_tx, born; unsigned rto; int tries;
    struct tun_dev *dev;
};

struct dnsq { int used, v6; unsigned short eport; struct sockaddr_in client; unsigned long long expires; };

/* one guest UDP socket: found by its source port on the loopback door, with a tunnel-side port of its own */
struct uflow {
    int used, connected, v6, warned;
    struct sockaddr_in guest;
    unsigned char dst[16]; unsigned short dport;        /* only for a connected socket */
    unsigned short lport; unsigned long long last; struct tun_dev *dev;
};

static struct tun_host *H;
static struct flow g_flow[MAX_FLOWS];
static struct dnsq g_dq[DNS_SLOTS];
static int g_door = -1, g_dns = -1;
static struct uflow g_uf[UDP_SLOTS];
static unsigned char g_resolver[4] = { 1, 1, 1, 1 };
static unsigned char g_resolver6[16] = { 0x26, 0x06, 0x47, 0x00, 0x47, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11 };   /* 2606:4700:4700::1111 */
static unsigned short g_next_uport = 50000;
static unsigned long long g_udp_idle = UDP_IDLE_MS;
static unsigned short g_next_port = 32768, g_next_eport = 40000;
static unsigned short g_ipid;

/* ---- checksums and packet building ----------------------------------------------------------------------------- */

static unsigned sum16(const unsigned char *p, size_t n, unsigned acc) {
    for (; n > 1; p += 2, n -= 2) acc += (unsigned)((p[0] << 8) | p[1]);
    if (n) acc += (unsigned)(p[0] << 8);
    return acc;
}
static unsigned short fold(unsigned acc) { while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16); return (unsigned short)~acc; }

/* the IP header for `plen` bytes of payload: 20 bytes (IPv4, checksum filled in) or 40 (IPv6). Addresses: 4 or 16 bytes. Returns its length. */
static unsigned ip_header(unsigned char *p, int v6, unsigned plen, unsigned char proto, const unsigned char *src, const unsigned char *dst) {
    if (v6) {
        memset(p, 0, 40);
        p[0] = 0x60; p[4] = plen >> 8; p[5] = plen & 0xff; p[6] = proto; p[7] = 64;
        memcpy(p + 8, src, 16); memcpy(p + 24, dst, 16);
        return 40;
    }
    unsigned tot = 20 + plen;
    memset(p, 0, 20);
    p[0] = 0x45; p[2] = tot >> 8; p[3] = tot & 0xff;
    unsigned short id = ++g_ipid; p[4] = id >> 8; p[5] = id & 0xff;
    p[6] = 0x40;                       /* DF */
    p[8] = 64; p[9] = proto;
    memcpy(p + 12, src, 4); memcpy(p + 16, dst, 4);
    unsigned short c = fold(sum16(p, 20, 0)); p[10] = c >> 8; p[11] = c & 0xff;
    return 20;
}

/* TCP/UDP checksum with the pseudo header of the packet's family */
static unsigned short l4_checksum(int v6, const unsigned char *ip, const unsigned char *seg, unsigned len, unsigned char proto) {
    unsigned acc = v6 ? sum16(ip + 8, 32, 0) : sum16(ip + 12, 8, 0);
    acc += proto; acc += len;
    acc = sum16(seg, len, acc);
    return fold(acc);
}

static void wr32(unsigned char *p, unsigned v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static unsigned rd32(const unsigned char *p) { return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3]; }
static unsigned rd16(const unsigned char *p) { return ((unsigned)p[0] << 8) | p[1]; }

static int nonzero(const unsigned char *p, size_t n) { while (n--) if (*p++) return 1; return 0; }
/* does the tunnel device have an address of this family? */
static int dev_has(struct tun_dev *d, int v6) { const struct tun_info *i = H->info(d); return v6 ? nonzero(i->addr6, 16) : i->addr != 0; }
/* the device's address of this family into a[4 or 16] */
static void dev_addr(struct tun_dev *d, int v6, unsigned char *a) {
    const struct tun_info *i = H->info(d);
    if (v6) memcpy(a, i->addr6, 16); else memcpy(a, &i->addr, 4);
}
/* the addresses of a packet that came out of the tunnel (4 or 16 bytes, in place) */
static const unsigned char *pkt_src(const unsigned char *ip, int v6) { return v6 ? ip + 8 : ip + 12; }
static const unsigned char *pkt_dst(const unsigned char *ip, int v6) { return v6 ? ip + 24 : ip + 16; }

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

/* one TCP segment into the tunnel */
static void tcp_out(struct tun_dev *d, int v6, const unsigned char *src, const unsigned char *dst, unsigned short sport, unsigned short dport,
                    unsigned seq, unsigned ack, unsigned char flags, const unsigned char *data, unsigned len, int with_mss, unsigned mss) {
    unsigned char pkt[40 + 24 + 1500 + 64 * 1024];
    unsigned hl = with_mss ? 24 : 20;
    if (len > 65535 - 40 - 24) return;
    unsigned ipl = v6 ? 40 : 20;
    unsigned char *t = pkt + ipl;
    memset(t, 0, hl);
    t[0] = sport >> 8; t[1] = sport & 0xff; t[2] = dport >> 8; t[3] = dport & 0xff;
    wr32(t + 4, seq); wr32(t + 8, ack);
    t[12] = (hl / 4) << 4; t[13] = flags; t[14] = RWIN >> 8; t[15] = RWIN & 0xff;
    if (with_mss) { t[20] = 2; t[21] = 4; t[22] = mss >> 8; t[23] = mss & 0xff; }
    if (len) memcpy(t + hl, data, len);
    ip_header(pkt, v6, hl + len, 6, src, dst);
    unsigned short c = l4_checksum(v6, pkt, t, hl + len, 6); t[16] = c >> 8; t[17] = c & 0xff;
    H->inject(d, pkt, ipl + hl + len);
}

static void flow_tcp(struct flow *f, unsigned char flags, unsigned seq, const unsigned char *data, unsigned len, int syn) {
    unsigned char me[16]; dev_addr(f->dev, f->v6, me);
    tcp_out(f->dev, f->v6, me, f->dst, f->lport, f->dport, seq, (flags & TH_ACK) ? f->rcv_nxt : 0, flags, data, len, syn, f->mss);
}

/* one UDP datagram into the tunnel; the caller has checked that the family and the size fit */
static void udp_out(struct tun_dev *d, int v6, const unsigned char *dst, unsigned short sport, unsigned short dport, const unsigned char *data, unsigned len) {
    unsigned char pkt[40 + 8 + 65535], me[16];
    unsigned ipl = v6 ? 40 : 20, ul = 8 + len;
    if (len > 65535 - 8 - 40) return;
    dev_addr(d, v6, me);
    unsigned char *u = pkt + ipl;
    u[0] = sport >> 8; u[1] = sport & 0xff; u[2] = dport >> 8; u[3] = dport & 0xff; u[4] = ul >> 8; u[5] = ul & 0xff; u[6] = u[7] = 0;
    if (len) memcpy(u + 8, data, len);
    ip_header(pkt, v6, ul, 17, me, dst);
    unsigned short c = l4_checksum(v6, pkt, u, ul, 17); if (!c) c = 0xffff;      /* mandatory over IPv6; harmless over IPv4 */
    u[6] = c >> 8; u[7] = c & 0xff;
    H->inject(d, pkt, ipl + ul);
}

/* ---- flows ----------------------------------------------------------------------------------------------------- */

static void flow_free(struct flow *f, int rst_peer, int rst_door) {
    if (!f->used) return;
    if (rst_peer && f->st >= F_SYN && f->dev) flow_tcp(f, TH_RST | TH_ACK, f->snd_nxt, NULL, 0, 0);
    if (f->dfd >= 0) {
        if (f->watched) H->unwatch(f->dfd);
        if (rst_door) { struct linger lg = { 1, 0 }; setsockopt(f->dfd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg); }   /* the guest sees a reset, not a clean end */
        close(f->dfd);
    }
    free(f->sbuf);
    memset(f, 0, sizeof *f); f->dfd = -1;
}

static struct flow *flow_new(int dfd) {
    for (int i = 0; i < MAX_FLOWS; i++) if (!g_flow[i].used) {
        struct flow *f = &g_flow[i]; memset(f, 0, sizeof *f);
        f->used = 1; f->dfd = dfd; f->st = F_HDR; f->born = H->now_ms();
        return f;
    }
    return NULL;
}

static int port_in_use(unsigned short p) {
    for (int i = 0; i < MAX_FLOWS; i++) if (g_flow[i].used && g_flow[i].st >= F_SYN && g_flow[i].lport == p) return 1;
    return 0;
}

static void door_events(struct flow *f);
static void door_cb(int fd, unsigned ev, void *ud);

/* data from the door into sbuf, then as many segments as the window allows, then the FIN once everything is out */
static void pump(struct flow *f) {
    if (f->st != F_EST) return;
    if (f->slen < SBUF && !f->door_eof && f->dfd >= 0) {
        for (;;) {
            unsigned room = SBUF - f->slen; if (!room) break;
            ssize_t r = recv(f->dfd, f->sbuf + f->slen, room, MSG_DONTWAIT);
            if (r > 0) { f->slen += (unsigned)r; continue; }
            if (r == 0) { f->door_eof = 1; f->fin_wanted = 1; break; }
            if (errno == EAGAIN || errno == EINTR) break;
            flow_free(f, 1, 1); return;                          /* the guest's socket broke: tell the far end */
        }
    }
    unsigned inflight = f->snd_nxt - f->snd_una - (f->fin_sent ? 1 : 0);
    unsigned wnd = f->peer_wnd < MAX_INFLIGHT ? f->peer_wnd : MAX_INFLIGHT;
    while (f->sent < f->slen) {
        unsigned avail = wnd > inflight ? wnd - inflight : 0;
        unsigned n = f->slen - f->sent; if (n > f->mss) n = f->mss; if (n > avail) n = avail;
        if (!n) break;
        if (f->snd_nxt == f->snd_una) { f->t_tx = H->now_ms(); f->rto = f->rto ? f->rto : 1000; }
        flow_tcp(f, TH_ACK | TH_PSH, f->snd_nxt, f->sbuf + f->sent, n, 0);
        f->sent += n; f->snd_nxt += n; inflight += n;
    }
    if (f->fin_wanted && !f->fin_sent && f->sent == f->slen) {
        if (f->snd_nxt == f->snd_una) { f->t_tx = H->now_ms(); f->rto = f->rto ? f->rto : 1000; }
        flow_tcp(f, TH_ACK | TH_FIN, f->snd_nxt, NULL, 0, 0);
        f->snd_nxt++; f->fin_sent = 1;
    }
    door_events(f);
}

/* read from the door only while there is room for it and the guest has not closed */
static void door_events(struct flow *f) {
    if (f->dfd < 0) return;
    int want = f->st == F_EST && f->slen < SBUF && !f->door_eof;
    /* not watched at all rather than watched for nothing: epoll reports a hung-up socket whatever is asked for, and that would spin */
    if (want && !f->watched) { if (H->watch(f->dfd, EPOLLIN, door_cb, f) == 0) f->watched = 1; }
    else if (!want && f->watched) { H->unwatch(f->dfd); f->watched = 0; }
}

static void flow_start(struct flow *f) {
    const unsigned char *h = f->hdr;
    struct tun_dev *d = H->active();
    if (memcmp(h, "AEHD", 4) || h[4] != 1 || (h[5] != 4 && h[5] != 6) || !d) { flow_free(f, 0, 1); return; }   /* not a header, or no tunnel: refuse */
    f->v6 = h[5] == 6;
    if (!dev_has(d, f->v6)) {                                   /* the tunnel has no address of that family: refused, never sent out another way */
        H->log("stack: TCP to an IPv%d destination refused: %s has no IPv%d address", f->v6 ? 6 : 4, H->info(d)->name, f->v6 ? 6 : 4);
        flow_free(f, 0, 1); return;
    }
    memset(f->dst, 0, 16); memcpy(f->dst, h + 8, f->v6 ? 16 : 4); f->dport = (unsigned short)((h[6] << 8) | h[7]);
    f->dev = d;
    unsigned mtu = H->info(d)->mtu;
    f->mss = f->v6 ? (mtu > 1280 ? mtu - 60 : 1220) : (mtu > 576 ? mtu - 40 : 536);
    f->sbuf = malloc(SBUF); if (!f->sbuf) { flow_free(f, 0, 1); return; }
    do { f->lport = g_next_port++; if (g_next_port > 60999) g_next_port = 32768; } while (port_in_use(f->lport));
    f->iss = (unsigned)random();
    f->snd_una = f->iss; f->snd_nxt = f->iss + 1;
    f->st = F_SYN; f->rto = 1000; f->tries = 0; f->t_tx = H->now_ms(); f->peer_wnd = 0;
    flow_tcp(f, TH_SYN, f->iss, NULL, 0, 1);
    door_events(f);                                             /* not read while the handshake runs: the guest's first bytes wait in its socket */
}

/* the door connection: first the 28 byte header, then (once established) data */
static void door_cb(int fd, unsigned ev, void *ud) {
    struct flow *f = ud; (void)ev;
    if (!f->used || f->dfd != fd) return;
    if (f->st == F_HDR) {
        ssize_t r = recv(fd, f->hdr + f->hdr_got, DOOR_HDR - f->hdr_got, MSG_DONTWAIT);
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) { flow_free(f, 0, 0); return; }
        if (r > 0) f->hdr_got += (unsigned)r;
        if (f->hdr_got == DOOR_HDR) flow_start(f);
        return;
    }
    pump(f);
}

static void door_accept(int fd, unsigned ev, void *ud) {
    (void)ev; (void)ud;
    int c;
    while ((c = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0) {
        struct flow *f = flow_new(c);
        if (!f) { close(c); continue; }
        if (H->watch(c, EPOLLIN, door_cb, f) < 0) { memset(f, 0, sizeof *f); f->dfd = -1; close(c); continue; }
        f->watched = 1;
    }
}

static void retransmit(struct flow *f) {
    if (f->st == F_SYN) { flow_tcp(f, TH_SYN, f->iss, NULL, 0, 1); return; }
    unsigned unsent_data = f->sent;                             /* bytes in flight from snd_una */
    if (unsent_data) { unsigned n = unsent_data < f->mss ? unsent_data : f->mss; flow_tcp(f, TH_ACK | TH_PSH, f->snd_una, f->sbuf, n, 0); }
    else if (f->fin_sent && !f->fin_acked) flow_tcp(f, TH_ACK | TH_FIN, f->snd_nxt - 1, NULL, 0, 0);
}

static void flow_tick(struct flow *f, unsigned long long now) {
    if (f->st == F_HDR) { if (now - f->born > 5000) flow_free(f, 0, 1); return; }
    int inflight = f->st == F_SYN || f->snd_nxt != f->snd_una;
    if (f->st == F_EST && !inflight && f->peer_wnd == 0 && f->sent < f->slen && now - f->t_tx > 1000) {   /* zero window: probe with one byte */
        flow_tcp(f, TH_ACK, f->snd_una, f->sbuf, 1, 0); f->t_tx = now; return;
    }
    if (!inflight || now - f->t_tx < f->rto) return;
    if (++f->tries > (f->st == F_SYN ? 5 : 8)) { flow_free(f, f->st == F_EST, 1); return; }
    retransmit(f);
    f->in_rec = 1; f->recover = f->snd_nxt;
    f->t_tx = now; f->rto = f->rto < 8000 ? f->rto * 2 : 8000;
}

/* ---- packets from the VPN app ---------------------------------------------------------------------------------- */

static void rst_for(struct tun_dev *d, int v6, const unsigned char *ip, const unsigned char *tcp, unsigned plen) {
    unsigned flags = tcp[13];
    if (flags & TH_RST) return;
    unsigned seq = rd32(tcp + 4), ack = rd32(tcp + 8);
    unsigned adv = plen + ((flags & TH_SYN) ? 1 : 0) + ((flags & TH_FIN) ? 1 : 0);
    if (flags & TH_ACK) tcp_out(d, v6, pkt_dst(ip, v6), pkt_src(ip, v6), (unsigned short)rd16(tcp + 2), (unsigned short)rd16(tcp), ack, 0, TH_RST, NULL, 0, 0, 0);
    else tcp_out(d, v6, pkt_dst(ip, v6), pkt_src(ip, v6), (unsigned short)rd16(tcp + 2), (unsigned short)rd16(tcp), 0, seq + adv, TH_RST | TH_ACK, NULL, 0, 0, 0);
}

static void tcp_in(struct tun_dev *d, int v6, const unsigned char *ip, unsigned ihl, unsigned tot) {
    const unsigned char *t = ip + ihl; unsigned tl = tot - ihl;
    if (tl < 20) return;
    unsigned doff = (unsigned)(t[12] >> 4) * 4;
    if (doff < 20 || doff > tl) return;
    unsigned sport = rd16(t), dport = rd16(t + 2), flags = t[13], seq = rd32(t + 4), ack = rd32(t + 8), win = rd16(t + 14);
    const unsigned char *data = t + doff; unsigned dlen = tl - doff;
    struct flow *f = NULL;
    for (int i = 0; i < MAX_FLOWS; i++)
        if (g_flow[i].used && g_flow[i].st >= F_SYN && g_flow[i].dev == d && g_flow[i].v6 == v6 && g_flow[i].lport == dport && g_flow[i].dport == sport
            && !memcmp(g_flow[i].dst, pkt_src(ip, v6), v6 ? 16 : 4)) { f = &g_flow[i]; break; }
    if (!f) { rst_for(d, v6, ip, t, dlen); return; }

    if (flags & TH_RST) {
        if (f->st == F_SYN ? (ack == f->iss + 1) : 1) flow_free(f, 0, 1);
        return;
    }
    if (f->st == F_SYN) {
        if (!(flags & TH_SYN) || !(flags & TH_ACK) || ack != f->iss + 1) return;
        f->rcv_nxt = seq + 1; f->snd_una = f->iss + 1; f->snd_nxt = f->snd_una; f->peer_wnd = win;
        for (unsigned o = 20; o + 1 < doff;) {                  /* the peer's MSS, if it sent one */
            if (t[o] == 0) break;
            if (t[o] == 1) { o++; continue; }
            unsigned ol = t[o + 1]; if (ol < 2 || o + ol > doff) break;
            if (t[o] == 2 && ol == 4) { unsigned m = rd16(t + o + 2); if (m >= 64 && m < f->mss) f->mss = m; }
            o += ol;
        }
        f->st = F_EST; f->tries = 0; f->rto = 1000;
        flow_tcp(f, TH_ACK, f->snd_nxt, NULL, 0, 0);
        pump(f);
        return;
    }
    /* established */
    if (flags & TH_SYN) { flow_tcp(f, TH_ACK, f->snd_nxt, NULL, 0, 0); return; }          /* a repeated SYN-ACK: our ACK was lost */
    if (flags & TH_ACK) {
        int adv = (int)(ack - f->snd_una), flight = (int)(f->snd_nxt - f->snd_una);
        if (adv > 0 && adv <= flight) {
            unsigned data_acked = (unsigned)adv;
            if (f->fin_sent && ack == f->snd_nxt) { f->fin_acked = 1; data_acked--; }
            if (data_acked > f->sent) data_acked = f->sent;
            memmove(f->sbuf, f->sbuf + data_acked, f->slen - data_acked);
            f->slen -= data_acked; f->sent -= data_acked; f->snd_una = ack;
            f->tries = 0; f->rto = 1000; f->t_tx = H->now_ms();
            if (f->in_rec) { if ((int)(ack - f->recover) < 0 && (f->sent || (f->fin_sent && !f->fin_acked))) retransmit(f); else f->in_rec = 0; }
        }
        f->peer_wnd = win;
    }
    int need_ack = 0;
    if (dlen) {
        unsigned off = 0;
        int rel = (int)(f->rcv_nxt - seq);
        if (rel > 0) off = (unsigned)rel < dlen ? (unsigned)rel : dlen;   /* a retransmission that overlaps what we have: take the new tail */
        if (rel >= 0 && off < dlen) {
            ssize_t w = send(f->dfd, data + off, dlen - off, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (w > 0) f->rcv_nxt += (unsigned)w;
            else if (!(w < 0 && (errno == EAGAIN || errno == EINTR))) { flow_free(f, 1, 1); return; }
        }
        need_ack = 1;
    }
    if ((flags & TH_FIN) && !f->peer_fin && seq + dlen == f->rcv_nxt) {
        f->peer_fin = 1; f->rcv_nxt++;
        shutdown(f->dfd, SHUT_WR);                              /* the guest reads end-of-file; it may still send */
        need_ack = 1;
    }
    if (need_ack) flow_tcp(f, TH_ACK, f->snd_nxt, NULL, 0, 0);
    if (f->fin_acked && f->peer_fin) { flow_free(f, 0, 0); return; }
    pump(f);
}

/* ---- the datagram door: DNS and every other UDP ---------------------------------------------------------------------- */

static struct uflow *uflow_find(const struct sockaddr_in *g) {
    for (int i = 0; i < UDP_SLOTS; i++)
        if (g_uf[i].used && g_uf[i].guest.sin_port == g->sin_port && g_uf[i].guest.sin_addr.s_addr == g->sin_addr.s_addr) return &g_uf[i];
    return NULL;
}

static int uport_in_use(unsigned short p) {
    for (int i = 0; i < UDP_SLOTS; i++) if (g_uf[i].used && g_uf[i].lport == p) return 1;
    return 0;
}

/* the flow of this guest socket; a new one takes a free slot, or the one that has been silent longest */
static struct uflow *uflow_get(const struct sockaddr_in *g) {
    struct uflow *u = uflow_find(g);
    if (u) return u;
    struct uflow *old = NULL;                                   /* a free slot, else the quietest unconnected flow, else the quietest connected one */
    for (int i = 0; i < UDP_SLOTS; i++) {
        if (!g_uf[i].used) { old = &g_uf[i]; break; }
        if (!old || (old->connected && !g_uf[i].connected) || (old->connected == g_uf[i].connected && g_uf[i].last < old->last)) old = &g_uf[i];
    }
    u = old; memset(u, 0, sizeof *u);                           /* (not marked used yet: the port search below must not find the slot itself) */
    u->guest = *g; u->last = H->now_ms();
    do { u->lport = g_next_uport++; if (g_next_uport > 60999) g_next_uport = 50000; } while (uport_in_use(u->lport));
    u->used = 1;
    return u;
}

/* a datagram of the guest's into the tunnel */
static void udp_send(struct uflow *u, int v6, const unsigned char *dst, unsigned short dport, const unsigned char *data, unsigned len) {
    struct tun_dev *d = H->active();
    if (!d) return;
    if (!dev_has(d, v6)) {
        if (!u->warned) { u->warned = 1; H->log("stack: UDP to an IPv%d destination dropped: %s has no IPv%d address", v6 ? 6 : 4, H->info(d)->name, v6 ? 6 : 4); }
        return;
    }
    unsigned mtu = H->info(d)->mtu, oh = v6 ? 48 : 28;
    if (len + oh > mtu) { H->log("stack: a UDP datagram of %u bytes does not fit the tunnel's MTU %u: dropped", len, mtu); return; }
    u->dev = d; u->last = H->now_ms();
    udp_out(d, v6, dst, u->lport, dport, data, len);
}

/* a plain datagram from a socket that never registered: a DNS query, for the resolver of whichever family the tunnel has */
static void dns_query(const struct sockaddr_in *from, const unsigned char *q, size_t n) {
    struct tun_dev *d = H->active();
    if (!d || n < 12) return;
    if ((q[2] & 0xf8) != 0 || rd16(q + 4) == 0) return;          /* not a standard query: it is no business of the resolver's (a datagram of a socket whose flow is gone) */
    int v6 = !dev_has(d, 0);
    if (v6 && !dev_has(d, 1)) return;
    if ((unsigned)n + (v6 ? 48 : 28) > H->info(d)->mtu) return;
    struct dnsq *s = NULL; unsigned long long now = H->now_ms();
    for (int i = 0; i < DNS_SLOTS; i++) if (!g_dq[i].used || g_dq[i].expires < now) { s = &g_dq[i]; break; }
    if (!s) return;
    s->used = 1; s->v6 = v6; s->client = *from; s->expires = now + 5000;
    s->eport = g_next_eport++; if (g_next_eport > 49999) g_next_eport = 40000;
    udp_out(d, v6, v6 ? g_resolver6 : g_resolver, s->eport, 53, q, (unsigned)n);
}

/* "AEHU" header + maybe payload (tunproto.h) */
static void udp_from_guest(const struct sockaddr_in *from, const unsigned char *q, size_t n) {
    int v6 = q[5] == 6, mode = q[24];
    unsigned short port = (unsigned short)rd16(q + 6);
    unsigned char dst[16]; memset(dst, 0, 16); memcpy(dst, q + 8, v6 ? 16 : 4);
    struct uflow *u = uflow_get(from);
    if (mode == TUN_UDP_CONNECT) {                              /* from now on the socket's plain datagrams go to this destination */
        u->connected = 1; u->v6 = v6; memcpy(u->dst, dst, 16); u->dport = port; u->last = H->now_ms(); u->warned = 0;
        return;
    }
    if (mode == TUN_UDP_DGRAM) udp_send(u, v6, dst, port, q + TUN_UDP_HDR, (unsigned)(n - TUN_UDP_HDR));
}

static void door_udp_cb(int fd, unsigned ev, void *ud) {
    (void)ev; (void)ud;
    static unsigned char q[TUN_UDP_HDR + 65535];
    for (;;) {
        struct sockaddr_in from; socklen_t fl = sizeof from;
        ssize_t n = recvfrom(fd, q, sizeof q, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
        if (n < 0) return;
        if (n >= TUN_UDP_HDR && !memcmp(q, "AEHU", 4) && q[4] == 1 && (q[5] == 4 || q[5] == 6)) { udp_from_guest(&from, q, (size_t)n); continue; }
        struct uflow *u = uflow_find(&from);
        if (u && u->connected) { udp_send(u, u->v6, u->dst, u->dport, q, (unsigned)n); continue; }
        dns_query(&from, q, (size_t)n);
    }
}

/* a UDP packet out of the tunnel: the answer to a DNS query, or a datagram for a guest socket */
static void udp_in(struct tun_dev *d, int v6, const unsigned char *ip, unsigned ihl, unsigned tot) {
    const unsigned char *u = ip + ihl; unsigned ul = tot - ihl;
    if (ul < 8) return;
    unsigned sport = rd16(u), dport = rd16(u + 2), len = rd16(u + 4);
    if (len < 8 || len > ul) return;
    const unsigned char *src = pkt_src(ip, v6); size_t al = v6 ? 16 : 4;
    if (sport == 53 && !memcmp(src, v6 ? g_resolver6 : g_resolver, al)) {
        for (int i = 0; i < DNS_SLOTS; i++)
            if (g_dq[i].used && g_dq[i].v6 == v6 && g_dq[i].eport == dport) {
                sendto(g_dns, u + 8, len - 8, MSG_DONTWAIT, (struct sockaddr *)&g_dq[i].client, sizeof g_dq[i].client);
                g_dq[i].used = 0;
                return;
            }
    }
    for (int i = 0; i < UDP_SLOTS; i++) {
        struct uflow *f = &g_uf[i];
        if (!f->used || f->lport != dport || f->dev != d) continue;
        /* a connected socket hears only the one it is connected to, like the kernel's own filter */
        if (f->connected && (f->v6 != v6 || f->dport != sport || memcmp(f->dst, src, al))) return;
        sendto(g_dns, u + 8, len - 8, MSG_DONTWAIT, (struct sockaddr *)&f->guest, sizeof f->guest);
        f->last = H->now_ms();
        return;
    }
}

/* ---- engine interface ------------------------------------------------------------------------------------------ */

static int listen_loopback(int type, int *port) {
    int s = socket(AF_INET, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0) return -1;
    int one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof a;
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || (type == SOCK_STREAM && listen(s, 64) < 0) || getsockname(s, (struct sockaddr *)&a, &l) < 0) { close(s); return -1; }
    *port = ntohs(a.sin_port);
    return s;
}

static int stack_init(struct tun_host *h, struct tun_opts *o) {
    H = h;
    for (int i = 0; i < MAX_FLOWS; i++) g_flow[i].dfd = -1;
    struct in_addr r; struct in6_addr r6;
    if (o->dns && inet_pton(AF_INET, o->dns, &r) == 1) memcpy(g_resolver, &r, 4);
    else { h->log("stack: bad resolver address"); return 1; }
    if (o->udp_idle_ms) g_udp_idle = o->udp_idle_ms;
    if (o->dns6) { if (inet_pton(AF_INET6, o->dns6, &r6) == 1) memcpy(g_resolver6, &r6, 16); else { h->log("stack: bad IPv6 resolver address"); return 1; } }
    srandom((unsigned)(time(NULL) ^ (getpid() << 8)));
    g_door = listen_loopback(SOCK_STREAM, &o->door_port);
    g_dns = listen_loopback(SOCK_DGRAM, &o->dns_port);
    if (g_door < 0 || g_dns < 0) { h->log("stack: cannot open the doors: %s", strerror(errno)); return 1; }
    if (h->watch(g_door, EPOLLIN, door_accept, NULL) < 0 || h->watch(g_dns, EPOLLIN, door_udp_cb, NULL) < 0) return 1;
    h->log("stack: connection door 127.0.0.1:%d, datagram door 127.0.0.1:%d, resolver %s", o->door_port, o->dns_port, o->dns);
    return 0;
}

static void *stack_attach(struct tun_host *h, struct tun_dev *d, const char *n, unsigned mtu, unsigned uid) { (void)h; (void)d; (void)n; (void)mtu; (void)uid; return NULL; }

static void kill_flows_of(struct tun_dev *d) {
    for (int i = 0; i < MAX_FLOWS; i++) if (g_flow[i].used && g_flow[i].dev == d) flow_free(&g_flow[i], 0, 1);
    for (int i = 0; i < DNS_SLOTS; i++) g_dq[i].used = 0;
    for (int i = 0; i < UDP_SLOTS; i++) if (g_uf[i].used && (g_uf[i].dev == d || !g_uf[i].dev)) memset(&g_uf[i], 0, sizeof g_uf[i]);
}
static void stack_detach(struct tun_host *h, struct tun_dev *d, void *ud) { (void)h; (void)ud; kill_flows_of(d); }
static void stack_deactivate(struct tun_host *h, struct tun_dev *d) { (void)h; kill_flows_of(d); }

static void stack_from_app(struct tun_host *h, struct tun_dev *d, void *ud, const unsigned char *p, size_t n) {
    (void)h; (void)ud;
    unsigned char me[16];
    if ((p[0] >> 4) == 4) {
        unsigned ihl = (unsigned)(p[0] & 15) * 4, tot = (unsigned)rd16(p + 2);
        if (tot > n || ihl < 20 || ihl > tot) return;
        dev_addr(d, 0, me);
        if (!dev_has(d, 0) || memcmp(p + 16, me, 4)) return;      /* not for the interface's address */
        if (rd16(p + 6) & 0x3fff) return;                       /* fragments are not reassembled */
        if (p[9] == 6) tcp_in(d, 0, p, ihl, tot);
        else if (p[9] == 17) udp_in(d, 0, p, ihl, tot);
    } else if ((p[0] >> 4) == 6) {
        if (n < 40) return;
        unsigned tot = 40 + rd16(p + 4);
        if (tot > n) return;
        dev_addr(d, 1, me);
        if (!dev_has(d, 1) || memcmp(p + 24, me, 16)) return;     /* not for the interface's address */
        if (p[6] == 6) tcp_in(d, 1, p, 40, tot);                  /* extension headers (fragments too) and ICMPv6 are not carried */
        else if (p[6] == 17) udp_in(d, 1, p, 40, tot);
    }
}

static void stack_tick(struct tun_host *h, struct tun_dev *d, void *ud) {
    (void)ud; (void)d;
    unsigned long long now = h->now_ms();
    for (int i = 0; i < MAX_FLOWS; i++) if (g_flow[i].used) flow_tick(&g_flow[i], now);
    for (int i = 0; i < UDP_SLOTS; i++) if (g_uf[i].used && !g_uf[i].connected && now - g_uf[i].last > g_udp_idle) memset(&g_uf[i], 0, sizeof g_uf[i]);
}

const struct tun_engine engine_stack = { "stack", 1, stack_init, stack_attach, stack_detach, stack_from_app, stack_tick, stack_deactivate };
