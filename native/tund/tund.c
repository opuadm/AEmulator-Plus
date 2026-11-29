/*
 * tund: the emulated TUN hub of AEmulator Plus. An ordinary host program, one per VM, started next to binderd.
 *
 *   tund [-v] [-e null|log|reflect|stack] [--dns <ip>] [--dns6 <ip6>] [--udp-idle <ms>] [--flag <file>] [--ports <file>] <socket-path>
 *
 * Guest processes that open /dev/net/tun are connected to <socket-path> by the runner (see tunproto.h). This program
 * runs the control exchange (TUNSETIFF: pick an interface name), then moves IP packets between the descriptor and an
 * engine (engine.h). It never touches the phone's network: the VPN stays inside the emulator, on top of whatever
 * internet the phone has (so VPN-on-VPN works).
 *
 * With the "stack" engine, guest TCP connections, UDP datagrams and DNS queries (IPv4 and IPv6) are turned into packets for the VPN app
 * (stack.c); the runner redirects them to the ports written to --ports while the --flag file exists. With any other engine nothing carries the guest's
 * traffic: a VPN app can bring its tunnel "up" and the guest's apps still reach the internet directly. tund says so on every attach.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "tunproto.h"
#include "engine.h"

#define MAX_DEV 32

struct tun_dev {
    int fd;                         /* -1: free slot */
    int attached;                   /* the TUNSETIFF exchange is done */
    unsigned flags, mtu, ifindex, uid, pid;
    unsigned addr, mask;            /* from TUN_CFG_*, network order */
    unsigned char addr6[16]; unsigned prefix6;   /* TUN_CFG_ADDR6; all zero: none */
    struct tun_info info;
    char name[TUN_IFNAMSIZ];
    const struct tun_engine *eng;
    void *ud;
    unsigned long long rx_pkts, rx_bytes, tx_pkts, tx_bytes, tx_drops, bad_pkts;
};

static struct tun_dev g_dev[MAX_DEV];
static unsigned g_next_ifindex = 100;
static int g_verbose;
static volatile sig_atomic_t g_stop;
static const struct tun_engine *g_engine = &engine_null;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...) {
    char ts[16]; time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    fprintf(stderr, "tund %s ", ts);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr); fflush(stderr);
}

/* ---- host side of the engine interface ------------------------------------------------------------------------- */

static int host_inject(struct tun_dev *d, const unsigned char *pkt, size_t len) {
    if (d->fd < 0 || !d->attached) return -ENODEV;
    if (len < 20 || len > TUN_MAX_PACKET) return -EINVAL;
    unsigned char buf[4 + TUN_MAX_PACKET];
    size_t off = 0;
    if (!(d->flags & TUN_IFF_NO_PI)) {                      /* packet information: 16 bit flags, 16 bit EtherType (network order) */
        unsigned short proto = ((pkt[0] >> 4) == 6) ? 0x86DD : 0x0800;
        buf[0] = buf[1] = 0; buf[2] = proto >> 8; buf[3] = proto & 0xff; off = 4;
    }
    memcpy(buf + off, pkt, len);
    ssize_t r = send(d->fd, buf, off + len, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (r < 0) { d->tx_drops++; return errno == EAGAIN ? -EAGAIN : -errno; }
    d->tx_pkts++; d->tx_bytes += len;
    return 0;
}

static const struct tun_info *host_info(struct tun_dev *d) {
    d->info.name = d->name; d->info.mtu = d->mtu; d->info.addr = d->addr; d->info.mask = d->mask; d->info.uid = d->uid;
    memcpy(d->info.addr6, d->addr6, 16); d->info.prefix6 = d->prefix6;
    return &d->info;
}

static int has_addr6(const struct tun_dev *d) { for (int i = 0; i < 16; i++) if (d->addr6[i]) return 1; return 0; }

/* the newest attached device that has an address (IPv4 or IPv6) */
static struct tun_dev *host_active(void) {
    struct tun_dev *best = NULL;
    for (int i = 0; i < MAX_DEV; i++)
        if (g_dev[i].fd >= 0 && g_dev[i].attached && (g_dev[i].addr || has_addr6(&g_dev[i])) && (!best || g_dev[i].ifindex > best->ifindex)) best = &g_dev[i];
    return best;
}

static unsigned long long host_now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}

/* every fd in the epoll set is described by one of these */
enum { K_LISTEN, K_TIMER, K_DEV, K_WATCH };
struct ent { int kind; int fd; struct tun_dev *dev; void (*cb)(int, unsigned, void *); void *ud; };
#define MAX_FD 4096
static struct ent *g_ent[MAX_FD];
static int g_ep = -1;

static int host_watch(int fd, unsigned events, void (*cb)(int, unsigned, void *), void *ud) {
    if (fd < 0 || fd >= MAX_FD || g_ent[fd]) return -EINVAL;
    struct ent *e = calloc(1, sizeof *e); if (!e) return -ENOMEM;
    e->kind = K_WATCH; e->fd = fd; e->cb = cb; e->ud = ud;
    struct epoll_event ev = { .events = events, .data.ptr = e };
    if (epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &ev) < 0) { int er = errno; free(e); return -er; }
    g_ent[fd] = e;
    return 0;
}
static int host_rewatch(int fd, unsigned events) {
    if (fd < 0 || fd >= MAX_FD || !g_ent[fd]) return -EINVAL;
    struct epoll_event ev = { .events = events, .data.ptr = g_ent[fd] };
    return epoll_ctl(g_ep, EPOLL_CTL_MOD, fd, &ev) < 0 ? -errno : 0;
}
static void host_unwatch(int fd) {
    if (fd < 0 || fd >= MAX_FD || !g_ent[fd]) return;
    epoll_ctl(g_ep, EPOLL_CTL_DEL, fd, NULL);
    free(g_ent[fd]); g_ent[fd] = NULL;       /* a pending event for it in the current batch is skipped by the check in the loop */
}

static struct tun_host g_host = { host_inject, logf_, host_info, host_active, host_watch, host_rewatch, host_unwatch, host_now_ms };

/* ---- devices --------------------------------------------------------------------------------------------------- */

static struct tun_dev *dev_by_name(const char *n) {
    for (int i = 0; i < MAX_DEV; i++) if (g_dev[i].fd >= 0 && g_dev[i].attached && !strcmp(g_dev[i].name, n)) return &g_dev[i];
    return NULL;
}

static int valid_name_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'; }

/* "" or a template with %d: the lowest free number; otherwise exactly that name, if it is free */
static int pick_name(const char *want, char out[TUN_IFNAMSIZ]) {
    char w[TUN_IFNAMSIZ]; memcpy(w, want, TUN_IFNAMSIZ); w[TUN_IFNAMSIZ - 1] = 0;
    size_t n = strlen(w);
    for (size_t i = 0; i < n; i++) if (!valid_name_char(w[i]) && !(w[i] == '%' && w[i + 1] == 'd' && w[i + 2] == 0)) return EINVAL;
    if (n == 0 || (n >= 2 && !strcmp(w + n - 2, "%d"))) {
        const char *prefix = n ? w : "tun"; size_t pl = n ? n - 2 : 3;
        if (pl == 0 || pl > 10) return EINVAL;
        for (int k = 0; k < 1000; k++) {
            char c[TUN_IFNAMSIZ]; memset(c, 0, sizeof c); snprintf(c, sizeof c, "%.*s%d", (int)pl, prefix, k);
            if (!dev_by_name(c)) { memcpy(out, c, TUN_IFNAMSIZ); return 0; }
        }
        return ENOSPC;
    }
    if (dev_by_name(w)) return EBUSY;
    memset(out, 0, TUN_IFNAMSIZ); memcpy(out, w, n);       /* nothing after the name: the request's own tail bytes are not echoed back */
    return 0;
}

static const char *g_flag_path;         /* --flag: exists while capture is on */
static int g_flag_on;
static int g_fam_on;                    /* the family files that exist: bit 0 = <flag>4, bit 1 = <flag>6 */

/* Added for AEmulator Plus (2026-11-29): which address families the tunnel has an address of, for the runner. The flag file says
 * "capture is on"; <flag>4 exists while the active device has an IPv4 address and <flag>6 while it has an IPv6 one (the same test as
 * the stack engine's dev_has()). The runner fails a connect() / sendto() to a family that is missing with ENETUNREACH, as a kernel
 * does for a destination it has no route to. Without that the guest's connect() to an IPv6 address (the door is on loopback) succeeds,
 * the hub then refuses the flow and the guest sees a reset after its handshake started: Chrome and WebView took the "connected"
 * IPv6 socket for the winner of their race, never tried IPv4, and every page died with ERR_CONNECTION_RESET (log 2026-11-29: 240
 * refused IPv6 connections, ~500 failed TLS handshakes, none of them reached the VPN app, which was working). */
static void fam_file(int v6, int on) {
    char p[1024];
    if (snprintf(p, sizeof p, "%s%c", g_flag_path, v6 ? '6' : '4') >= (int)sizeof p) return;
    if (on) { int f = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0644); if (f >= 0) close(f); }
    else unlink(p);
}
static void set_fam(int mask) {
    for (int b = 0; b < 2; b++) if ((mask & (1 << b)) && !(g_fam_on & (1 << b))) fam_file(b, 1);      /* new ones first ... */
    for (int b = 0; b < 2; b++) if (!(mask & (1 << b)) && (g_fam_on & (1 << b))) fam_file(b, 0);      /* ... then the ones that went */
    g_fam_on = mask;
}
static const char *fam_text(int mask) { return mask == 3 ? "IPv4 and IPv6" : mask == 2 ? "IPv6 only" : mask == 1 ? "IPv4 only" : "no address"; }

/* the "capture is on" flag: the runner redirects the guest's connections only while this file exists */
static void update_flag(void) {
    struct tun_dev *a = g_engine->captures ? host_active() : NULL;
    int want = a != NULL;
    int fam = a ? ((a->addr ? 1 : 0) | (has_addr6(a) ? 2 : 0)) : 0;
    if (!g_flag_path) { g_flag_on = want; return; }
    if (want && fam != g_fam_on) {                                  /* the families are there before the flag is, and change under it */
        set_fam(fam);
        if (g_flag_on) logf_("capture: the tunnel now has %s", fam_text(fam));
    }
    if (want != g_flag_on) {
        if (want) {
            int f = open(g_flag_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644); if (f >= 0) close(f);
            logf_("capture ON: the guest's connections now go through the tunnel (%s: a connection of the other family fails with ENETUNREACH)", fam_text(fam));
        } else {
            unlink(g_flag_path);                                    /* the flag goes first, so that the runner never sees a flag without families */
            logf_("capture OFF: no tunnel is up, the guest's connections go out directly again");
        }
        g_flag_on = want;
    }
    if (!want && g_fam_on) set_fam(0);
}

static void dev_close(struct tun_dev *d) {
    if (d->fd < 0) return;
    struct tun_dev *was_active = host_active();
    if (d->attached) {
        if (g_engine->deactivate && was_active == d) g_engine->deactivate(&g_host, d);
        if (d->eng && d->eng->detach) d->eng->detach(&g_host, d, d->ud);
        logf_("%s: closed (app->guest %llu pkts / %llu bytes, guest->app %llu pkts / %llu bytes, %llu dropped, %llu malformed)",
              d->name, d->rx_pkts, d->rx_bytes, d->tx_pkts, d->tx_bytes, d->tx_drops, d->bad_pkts);
    }
    int fd = d->fd;
    epoll_ctl(g_ep, EPOLL_CTL_DEL, fd, NULL);
    if (fd < MAX_FD) { free(g_ent[fd]); g_ent[fd] = NULL; }
    close(fd);
    memset(d, 0, sizeof *d); d->fd = -1;
    update_flag();
}

static void reply(struct tun_dev *d, int err, const char *name) {
    struct tun_rep r; memset(&r, 0, sizeof r);
    r.magic = TUN_MAGIC; r.version = TUN_VERSION; r.type = TUN_REP_SETIFF; r.err = err; r.mtu = d->mtu; r.ifindex = d->ifindex;
    if (name) memcpy(r.name, name, TUN_IFNAMSIZ);
    send(d->fd, &r, sizeof r, MSG_NOSIGNAL);
}

/* the first message of a connection. Returns 0 to keep it, -1 to drop it */
/* a configuration message (TUN_REQ_CFG): sets the address / mask / MTU of a device by name, answers err only, then the connection ends */
static int is_link_local6(const unsigned char *a) { return a[0] == 0xfe && (a[1] & 0xc0) == 0x80; }

static void handle_cfg(struct tun_dev *c, const unsigned char *msg, ssize_t n) {
    if (n == (ssize_t)sizeof(struct tun_cfg6)) {            /* an IPv6 address */
        struct tun_cfg6 q; int err = 0; memcpy(&q, msg, sizeof q); q.name[TUN_IFNAMSIZ - 1] = 0;
        struct tun_dev *d = dev_by_name(q.name);
        int zero = 1; for (int i = 0; i < 16; i++) if (q.addr[i]) zero = 0;
        if (q.op != TUN_CFG_ADDR6 || q.prefix < 1 || q.prefix > 128 || zero || q.addr[0] == 0xff) err = EINVAL;
        else if (!d) err = ENODEV;
        else if (!has_addr6(d) || (is_link_local6(d->addr6) && !is_link_local6(q.addr))) {
            /* the first address wins, except that a link-local one only holds the place until a real one comes */
            memcpy(d->addr6, q.addr, 16); d->prefix6 = q.prefix;
            char t[INET6_ADDRSTRLEN]; inet_ntop(AF_INET6, q.addr, t, sizeof t);
            logf_("%s: address %s/%u", d->name, t, q.prefix);
        }
        reply(c, err, NULL);
        if (!err) update_flag();
        return;
    }
    struct tun_cfg q; int err = 0;
    if (n != (ssize_t)sizeof q) { reply(c, EINVAL, NULL); return; }
    memcpy(&q, msg, sizeof q); q.name[TUN_IFNAMSIZ - 1] = 0;
    struct tun_dev *d = dev_by_name(q.name);
    if (!d) err = ENODEV;
    else if (q.op == TUN_CFG_ADDR) { d->addr = q.value; }
    else if (q.op == TUN_CFG_NETMASK) { d->mask = q.value; }
    else if (q.op == TUN_CFG_MTU) { if (q.value >= 68 && q.value <= 65535) d->mtu = q.value; else err = EINVAL; }
    else err = EINVAL;
    reply(c, err, NULL);
    if (!err && q.op == TUN_CFG_ADDR) {
        unsigned char *ip = (unsigned char *)&q.value;
        logf_("%s: address %u.%u.%u.%u", d->name, ip[0], ip[1], ip[2], ip[3]);
        update_flag();
    }
}

static int handle_hello(struct tun_dev *d, const unsigned char *msg, ssize_t n) {
    if (n >= 8) {                                           /* magic, version, type: a configuration message is not a TUNSETIFF */
        unsigned short ty; memcpy(&ty, msg + 6, 2);
        if (ty == TUN_REQ_CFG) { handle_cfg(d, msg, n); return -1; }
    }
    struct tun_req q;
    if (n != (ssize_t)sizeof q) { logf_("fd %d: hello of %zd bytes, dropped", d->fd, n); return -1; }
    memcpy(&q, msg, sizeof q);
    if (q.magic != TUN_MAGIC || q.type != TUN_REQ_SETIFF) { logf_("fd %d: not a TUNSETIFF request, dropped", d->fd); return -1; }
    if (q.version != TUN_VERSION) { reply(d, EPROTO, NULL); return -1; }
    if (q.flags & TUN_IFF_TAP || !(q.flags & TUN_IFF_TUN)) { logf_("fd %d: TAP or no device type asked for (flags 0x%x): refused", d->fd, q.flags); reply(d, EINVAL, NULL); return -1; }
    char name[TUN_IFNAMSIZ];
    int e = pick_name(q.name, name);
    if (e) { reply(d, e, NULL); return -1; }
    d->flags = q.flags; d->uid = q.uid; d->pid = q.pid; d->mtu = TUN_MTU_DEFAULT; d->ifindex = g_next_ifindex++;
    memcpy(d->name, name, TUN_IFNAMSIZ);
    d->attached = 1; d->eng = g_engine;
    d->ud = g_engine->attach ? g_engine->attach(&g_host, d, d->name, d->mtu, d->uid) : NULL;
    reply(d, 0, d->name);
    logf_("%s: attached for uid %u pid %u (flags 0x%x, ifindex %u, engine %s)", d->name, d->uid, d->pid, d->flags, d->ifindex, g_engine->name);
    if (strcmp(g_engine->name, "stack"))
        logf_("%s: WARNING: engine \"%s\" cannot carry the guest's traffic: apps are NOT being routed through this tunnel", d->name, g_engine->name);
    return 0;
}

/* a packet only goes on if its own headers agree with how long it is */
static int ip_ok(const unsigned char *p, size_t n) {
    if (n < 20) return 0;
    if ((p[0] >> 4) == 4) {
        size_t ihl = (size_t)(p[0] & 15) * 4, tot = ((size_t)p[2] << 8) | p[3];
        return ihl >= 20 && tot >= ihl && tot <= n;
    }
    if ((p[0] >> 4) == 6) return n >= 40 && 40 + (((size_t)p[4] << 8) | p[5]) <= n;
    return 0;
}

static void handle_packet(struct tun_dev *d, unsigned char *p, ssize_t n) {
    if (!(d->flags & TUN_IFF_NO_PI)) { if (n < 4) { d->bad_pkts++; return; } p += 4; n -= 4; }
    if (!ip_ok(p, (size_t)n)) { d->bad_pkts++; return; }
    d->rx_pkts++; d->rx_bytes += (unsigned long long)n;
    if (d->eng && d->eng->from_app) d->eng->from_app(&g_host, d, d->ud, p, (size_t)n);
}

/* ---- main loop ------------------------------------------------------------------------------------------------- */

static void on_sig(int s) { (void)s; g_stop = 1; }

static int listen_on(const char *path) {
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0) return -1;
    struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a.sun_path) { errno = ENAMETOOLONG; return -1; }
    strcpy(a.sun_path, path);
    unlink(path);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 16) < 0) return -1;
    chmod(path, 0666);
    return s;
}

static int add_ent(int kind, int fd, struct tun_dev *d) {
    if (fd < 0 || fd >= MAX_FD) return -1;
    struct ent *e = calloc(1, sizeof *e); if (!e) return -1;
    e->kind = kind; e->fd = fd; e->dev = d;
    struct epoll_event ev = { .events = EPOLLIN, .data.ptr = e };
    if (epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &ev) < 0) { free(e); return -1; }
    g_ent[fd] = e;
    return 0;
}

static void usage(void) { fprintf(stderr, "usage: tund [-v] [-e null|log|reflect|stack] [--dns <ip>] [--dns6 <ip6>] [--udp-idle <ms>] [--flag <file>] [--ports <file>] <socket-path>\n"); }

int main(int argc, char **argv) {
    const char *path = NULL, *ename = "null", *portfile = NULL;
    struct tun_opts opts = { "1.1.1.1", NULL, 0, 0, 0 };
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) g_verbose = 1;
        else if (!strcmp(argv[i], "-e") && i + 1 < argc) ename = argv[++i];
        else if (!strcmp(argv[i], "--dns") && i + 1 < argc) opts.dns = argv[++i];
        else if (!strcmp(argv[i], "--dns6") && i + 1 < argc) opts.dns6 = argv[++i];
        else if (!strcmp(argv[i], "--udp-idle") && i + 1 < argc) opts.udp_idle_ms = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--flag") && i + 1 < argc) g_flag_path = argv[++i];
        else if (!strcmp(argv[i], "--ports") && i + 1 < argc) portfile = argv[++i];
        else if (argv[i][0] != '-') path = argv[i];
        else { usage(); return 2; }
    }
    if (!path) { usage(); return 2; }
    if (!strcmp(ename, "null")) g_engine = &engine_null;
    else if (!strcmp(ename, "log")) g_engine = &engine_log;
    else if (!strcmp(ename, "reflect")) g_engine = &engine_reflect;
    else if (!strcmp(ename, "stack")) g_engine = &engine_stack;
    else { fprintf(stderr, "tund: no engine \"%s\"\n", ename); return 2; }
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_sig; sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    for (int i = 0; i < MAX_DEV; i++) g_dev[i].fd = -1;
    if (g_flag_path) { unlink(g_flag_path); g_fam_on = 3; set_fam(0); }   /* a flag (and family files) left by a crashed run must not turn capture on */

    int ls = listen_on(path);
    if (ls < 0) { logf_("cannot listen on %s: %s", path, strerror(errno)); return 1; }
    g_ep = epoll_create1(EPOLL_CLOEXEC);
    add_ent(K_LISTEN, ls, NULL);
    int tf = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    struct itimerspec its = { { 0, 100000000 }, { 0, 100000000 } };
    timerfd_settime(tf, 0, &its, NULL);
    add_ent(K_TIMER, tf, NULL);
    if (g_engine->init && g_engine->init(&g_host, &opts) != 0) { logf_("engine %s failed to start", g_engine->name); return 1; }
    if (portfile) {                                          /* written last, atomically: whoever waits for it can rely on the rest being ready */
        char tmp[512]; snprintf(tmp, sizeof tmp, "%s.tmp", portfile);
        FILE *f = fopen(tmp, "w");
        if (f) { fprintf(f, "%d %d\n", opts.door_port, opts.dns_port); fclose(f); rename(tmp, portfile); }
    }
    logf_("listening on %s (engine %s)", path, g_engine->name);

    static unsigned char buf[4 + TUN_MAX_PACKET + 1];
    while (!g_stop) {
        struct epoll_event evs[32];
        int n = epoll_wait(g_ep, evs, 32, 1000);
        if (n < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < n; i++) {
            struct ent *e = evs[i].data.ptr; int efd = e->fd;
            if (efd < MAX_FD && g_ent[efd] != e) continue;     /* closed earlier in this batch */
            if (e->kind == K_LISTEN) {
                int c;
                while ((c = accept4(ls, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0) {
                    struct tun_dev *d = NULL;
                    for (int k = 0; k < MAX_DEV; k++) if (g_dev[k].fd < 0) { d = &g_dev[k]; break; }
                    if (!d) { logf_("too many devices"); close(c); continue; }
                    memset(d, 0, sizeof *d); d->fd = c;
                    if (add_ent(K_DEV, c, d) < 0) { close(c); d->fd = -1; }
                }
            } else if (e->kind == K_TIMER) {
                unsigned long long x; if (read(tf, &x, sizeof x) < 0) { /* nothing to do */ }
                for (int k = 0; k < MAX_DEV; k++)
                    if (g_dev[k].fd >= 0 && g_dev[k].attached && g_dev[k].eng && g_dev[k].eng->tick) g_dev[k].eng->tick(&g_host, &g_dev[k], g_dev[k].ud);
            } else if (e->kind == K_WATCH) {
                e->cb(efd, evs[i].events, e->ud);
            } else {
                struct tun_dev *d = e->dev;
                for (;;) {
                    ssize_t r = recv(d->fd, buf, sizeof buf, MSG_DONTWAIT);
                    if (r < 0) { if (errno == EAGAIN || errno == EINTR) break; dev_close(d); break; }
                    if (r == 0) { dev_close(d); break; }
                    if (!d->attached) { if (handle_hello(d, buf, r) < 0) { dev_close(d); break; } update_flag(); }
                    else handle_packet(d, buf, r);
                }
            }
        }
    }
    for (int k = 0; k < MAX_DEV; k++) dev_close(&g_dev[k]);
    if (g_flag_path) { unlink(g_flag_path); set_fam(0); }
    unlink(path);
    logf_("stopped");
    return 0;
}
