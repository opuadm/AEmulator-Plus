/*
 * Added for AEmulator Plus (2026-11-28): the wire format between a guest process and tund, the emulated TUN hub.
 *
 * A guest that opens /dev/net/tun (or /dev/tun) gets a SOCK_SEQPACKET unix socket connected to tund instead of the phone's
 * TUN driver (an app may not open that one). The socket goes through one control exchange, then carries raw IP packets:
 *
 *   guest -> tund   struct tun_req   (sent by the runner when the guest issues ioctl TUNSETIFF)
 *   tund  -> guest  struct tun_rep   (the interface name tund chose, or an error)
 *   then, both ways, one IP packet per message (with a 4 byte packet-information header unless IFF_NO_PI was asked for).
 *
 * Packets READ from the descriptor are what the guest's apps sent into the tunnel; packets WRITTEN to it are what the
 * VPN app wants delivered to the guest's apps - exactly as with a kernel TUN device. Because read() and write() on the
 * descriptor are ordinary socket calls, the runner needs no hook for them, and the descriptor survives being passed
 * over (emulated) binder from system_server to the VPN app.
 *
 * Shared by tund.c (host, libc) and the runner (freestanding): plain C, fixed-size little-endian fields, no includes.
 */
#ifndef AEMU_TUNPROTO_H
#define AEMU_TUNPROTO_H

#define TUN_MAGIC     0x4e544541u   /* "AETN" */
#define TUN_VERSION   1
#define TUN_REQ_SETIFF 1
#define TUN_REP_SETIFF 2
#define TUN_REQ_CFG   3       /* a short-lived connection that tells the hub what an interface was configured with */
#define TUN_IFNAMSIZ  16
#define TUN_MTU_DEFAULT 1500
#define TUN_MAX_PACKET  65535

/* the Linux values, so the runner can pass the guest's own flags straight through */
#define TUN_IFF_TUN    0x0001
#define TUN_IFF_TAP    0x0002
#define TUN_IFF_NO_PI  0x1000

struct tun_req {
    unsigned int magic;             /* TUN_MAGIC */
    unsigned short version;         /* TUN_VERSION */
    unsigned short type;            /* TUN_REQ_SETIFF */
    unsigned int flags;             /* ifr_flags of the guest's TUNSETIFF */
    unsigned int uid;               /* the guest uid that opened the device (as the runner sees it) */
    unsigned int pid;
    char name[TUN_IFNAMSIZ];        /* ifr_name: "tun%d" asks for any free one */
};

struct tun_rep {
    unsigned int magic;
    unsigned short version;
    unsigned short type;            /* TUN_REP_SETIFF */
    int err;                        /* 0, or a positive errno */
    unsigned int mtu;
    unsigned int ifindex;
    char name[TUN_IFNAMSIZ];        /* the name given; the runner copies it back into the guest's ifreq */
};


/* The runner sees the framework configure the interface through ordinary socket ioctls (SIOCSIFADDR ...), not on the
 * descriptor. It tells the hub over a connection of its own: one message, one tun_rep back (err only), then both sides close. */
#define TUN_CFG_ADDR    1       /* value: IPv4 address, network byte order */
#define TUN_CFG_MTU     2       /* value: MTU */
#define TUN_CFG_NETMASK 3       /* value: IPv4 netmask, network byte order */
#define TUN_CFG_ADDR6   4       /* an IPv6 address: sent as a struct tun_cfg6 (see below) */
struct tun_cfg {
    unsigned int magic;
    unsigned short version;
    unsigned short type;            /* TUN_REQ_CFG */
    unsigned int op;                /* TUN_CFG_* */
    unsigned int value;
    char name[TUN_IFNAMSIZ];        /* the interface, as TUNSETIFF named it */
};


/* An IPv6 address (the framework's SIOCSIFADDR on an AF_INET6 socket, struct in6_ifreq) does not fit in tun_cfg. Added 2026-11-29.
 * The hub tells the two apart by the message's size. */
struct tun_cfg6 {
    unsigned int magic;
    unsigned short version;
    unsigned short type;            /* TUN_REQ_CFG */
    unsigned int op;                /* TUN_CFG_ADDR6 */
    unsigned int prefix;            /* prefix length, 1..128 */
    char name[TUN_IFNAMSIZ];
    unsigned char addr[16];
};

/* The datagram door (added 2026-11-29). The stack engine's loopback UDP socket (the "DNS door", port in AEMU64_NETDNS) carries
 * every guest UDP datagram that is not a plain DNS query. The runner puts this header in front (28 bytes, like the connection
 * door's "AEHD" one):
 *     "AEHU" | 1 | family (4 or 6) | port (2, big endian) | address (16 bytes; IPv4 in the first four) | mode | 3 reserved
 *   mode TUN_UDP_DGRAM    header + payload: one datagram for that destination (a socket that is not connected)
 *   mode TUN_UDP_CONNECT  header only: this socket (the datagram's source port) is connected to that destination; its later
 *                         datagrams carry no header, and only that destination's replies reach it
 * A datagram without a header from a socket that did not register is a DNS query for the configured resolver, as before. */
#define TUN_UDP_HDR      28
#define TUN_UDP_DGRAM    0
#define TUN_UDP_CONNECT  1

#endif
