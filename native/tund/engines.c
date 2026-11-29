/* Added for AEmulator Plus (2026-11-28): the two engines that exist so far. See engine.h. */
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include "engine.h"

struct null_ud { unsigned long long pkts; };

/* "null": drops everything and counts (the fail-closed default: nothing is delivered to the guest that nobody vouched for) */
static void *null_attach(struct tun_host *h, struct tun_dev *d, const char *ifname, unsigned mtu, unsigned uid) {
    (void)h; (void)d; (void)ifname; (void)mtu; (void)uid;
    static struct null_ud u[32]; static int n;       /* tund has at most 32 devices */
    return &u[n++ % 32];
}
static void null_from_app(struct tun_host *h, struct tun_dev *d, void *ud, const unsigned char *p, size_t n) {
    (void)h; (void)d; (void)p; (void)n; ((struct null_ud *)ud)->pkts++;
}
const struct tun_engine engine_null = { "null", 0, NULL, null_attach, NULL, null_from_app, NULL, NULL };

/* "log": one line per packet, for working out what a VPN app writes into its tunnel */
static void describe(struct tun_host *h, const unsigned char *p, size_t n) {
    char s[INET6_ADDRSTRLEN], t[INET6_ADDRSTRLEN];
    if ((p[0] >> 4) == 4 && n >= 20) {
        inet_ntop(AF_INET, p + 12, s, sizeof s); inet_ntop(AF_INET, p + 16, t, sizeof t);
        h->log("app->guest IPv4 %s -> %s proto %u len %zu", s, t, p[9], n);
    } else if ((p[0] >> 4) == 6 && n >= 40) {
        inet_ntop(AF_INET6, p + 8, s, sizeof s); inet_ntop(AF_INET6, p + 24, t, sizeof t);
        h->log("app->guest IPv6 %s -> %s next %u len %zu", s, t, p[6], n);
    }
}
static void log_from_app(struct tun_host *h, struct tun_dev *d, void *ud, const unsigned char *p, size_t n) { (void)d; (void)ud; describe(h, p, n); }
const struct tun_engine engine_log = { "log", 0, NULL, null_attach, NULL, log_from_app, NULL, NULL };

/* "reflect": hands every packet the app writes straight back for it to read. Debugging only: proves both directions of
 * the descriptor (and the packet-information header) work without a VPN server. Never a routing engine. */
static void reflect_from_app(struct tun_host *h, struct tun_dev *d, void *ud, const unsigned char *p, size_t n) { (void)ud; h->inject(d, p, n); }
const struct tun_engine engine_reflect = { "reflect", 0, NULL, null_attach, NULL, reflect_from_app, NULL, NULL };
