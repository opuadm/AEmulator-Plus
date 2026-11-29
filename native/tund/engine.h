/*
 * Added for AEmulator Plus (2026-11-28): what sits on the "kernel" side of an emulated TUN device.
 *
 * With a real TUN device the kernel's network stack is the other end: it turns the sockets of the apps into IP packets for
 * the VPN app to read, and turns the packets the VPN app writes back into data on those sockets. Here the sockets of the
 * guest are the phone's own, so that other end has to be built. An engine is that piece. tund calls into it; it calls back
 * through struct tun_host to put packets into the tunnel and to be woken up by file descriptors.
 *
 * Engines are plain structs of function pointers, picked by name on the command line (tund -e <name>):
 *   null, log, reflect  debugging; carry nothing
 *   stack               turns guest TCP connections, UDP datagrams and DNS queries into IPv4/IPv6 packets (stack.c)
 */
#ifndef AEMU_TUND_ENGINE_H
#define AEMU_TUND_ENGINE_H
#include <stddef.h>

struct tun_dev;     /* one attached device, owned by tund */

struct tun_info {
    const char *name;
    unsigned mtu;
    unsigned addr;      /* IPv4 address given to the interface, network byte order; 0: not configured yet */
    unsigned mask;      /* netmask, network byte order (0 if unknown) */
    unsigned char addr6[16];    /* IPv6 address given to the interface; all zero: none (added 2026-11-29) */
    unsigned prefix6;
    unsigned uid;       /* the guest uid that opened the device (the framework's system_server, not the VPN app) */
};

struct tun_host {
    /* queue one IP packet (no PI header) for the VPN app to read; returns 0 or -errno (-EAGAIN: its queue is full) */
    int (*inject)(struct tun_dev *d, const unsigned char *pkt, size_t len);
    void (*log)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    const struct tun_info *(*info)(struct tun_dev *d);
    /* the device traffic goes into: the newest attached one that has an address (IPv4 or IPv6). NULL while there is none (no VPN is up) */
    struct tun_dev *(*active)(void);
    /* be called back when `fd` is ready; events are EPOLLIN/EPOLLOUT. Only fds below 4096. */
    int (*watch)(int fd, unsigned events, void (*cb)(int fd, unsigned events, void *ud), void *ud);
    int (*rewatch)(int fd, unsigned events);
    void (*unwatch)(int fd);
    unsigned long long (*now_ms)(void);
};

struct tun_opts {
    const char *dns;    /* the resolver DNS queries are sent to through the tunnel (dotted quad) */
    const char *dns6;   /* ... when the tunnel has only an IPv6 address (added 2026-11-29); NULL: the built-in default */
    unsigned long long udp_idle_ms;   /* how long the flow of an unconnected UDP socket lives idle; 0: 120 s (added 2026-11-29; for tests) */
    int door_port;      /* out: loopback TCP port of the connection door (stack engine) */
    int dns_port;       /* out: loopback UDP port of the datagram door: DNS queries and, behind an "AEHU" header, all other UDP (stack engine) */
};

struct tun_engine {
    const char *name;
    int captures;       /* 1: the engine takes the guest's traffic, so tund raises the "capture is on" flag while a device has an address */
    int (*init)(struct tun_host *h, struct tun_opts *o);    /* once, before any device; may be NULL; non-zero: refuse to start */
    /* a device was attached / went away; the returned pointer is kept by tund and given back as `ud` */
    void *(*attach)(struct tun_host *h, struct tun_dev *d, const char *ifname, unsigned mtu, unsigned uid);
    void (*detach)(struct tun_host *h, struct tun_dev *d, void *ud);
    /* the VPN app wrote a packet to the device: it is to be delivered to the guest's apps */
    void (*from_app)(struct tun_host *h, struct tun_dev *d, void *ud, const unsigned char *pkt, size_t len);
    /* about every 100 ms, once per device */
    void (*tick)(struct tun_host *h, struct tun_dev *d, void *ud);
    /* the device lost its address or went away: end the flows that used it */
    void (*deactivate)(struct tun_host *h, struct tun_dev *d);
};

extern const struct tun_engine engine_null;
extern const struct tun_engine engine_log;
extern const struct tun_engine engine_reflect;   /* debugging only */
extern const struct tun_engine engine_stack;
#endif
