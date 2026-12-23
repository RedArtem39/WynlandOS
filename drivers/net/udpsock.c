/*
 * WynlandOS - UDP sockets (include/wynland/udpsock.h)
 *
 * Copyright (C) 2026 Red_Artem39. GPL-2.0-or-later.
 */
#include <wynland/udpsock.h>
#include <wynland/sched.h>
#include <wynland/signal.h>
#include <wynland/net.h>
#include <wynland/heap.h>
#include <wynland/random.h>
#include <wynland/spinlock.h>
#include <wynland/usercopy.h>

extern bool net_send_udp(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port, const void *data, uint32_t len);
extern uint32_t net_get_ip(void);
extern uint64_t timer_get_ms(void);
extern WaitQueue g_poll_any_wq;   /* kernel/unix_socket.c: poll() on several fds */

typedef struct {
    bool     in_use, shared;
    uint32_t refs;                /* open files on it */
    uint32_t users;               /* readers inside it: its place is not given away */
    uint16_t port, remote_port;
    uint32_t remote_ip;           /* connected: heard and sent to */
    /* a ring of datagrams, each a Head and its bytes. One datagram's room
       lost the A answer to the AAAA one, 8 of them most of a QUIC burst. */
    uint8_t *ring;
    uint32_t head, used;
    WaitQueue wq;                 /* never freed or cleared: poll() may sleep on it */
} UdpSocket;

typedef struct { uint32_t len, ip; uint16_t port, pad; } Head;

static UdpSocket *g_socks[UDP_MAX_SOCKETS];
static uint32_t g_top;
/* the sockets between the receive path (the timer IRQ) and the calls */
static Spinlock g_udp_lock = SPINLOCK_INIT("udp");

static UdpSocket *get(int idx)    /* (g_udp_lock, or a file's reference) */
{
    return idx >= 0 && idx < UDP_MAX_SOCKETS && g_socks[idx] && g_socks[idx]->in_use ? g_socks[idx] : NULL;
}

static void ring_in(UdpSocket *s, uint32_t pos, const void *p, uint32_t n)
{
    pos %= UDP_RX_BUF_SIZE;
    uint32_t first = UDP_RX_BUF_SIZE - pos < n ? UDP_RX_BUF_SIZE - pos : n;
    memcpy(s->ring + pos, p, first);
    if (n > first) memcpy(s->ring, (const uint8_t *)p + first, n - first);
}
static void ring_out(const UdpSocket *s, uint32_t pos, void *p, uint32_t n)
{
    pos %= UDP_RX_BUF_SIZE;
    uint32_t first = UDP_RX_BUF_SIZE - pos < n ? UDP_RX_BUF_SIZE - pos : n;
    memcpy(p, s->ring + pos, first);
    if (n > first) memcpy((uint8_t *)p + first, s->ring, n - first);
}

static bool port_taken(uint16_t port, const UdpSocket *but, bool share)
{
    for (uint32_t i = 0; i < g_top; i++) {
        UdpSocket *s = g_socks[i];
        if (s && s != but && s->in_use && s->port == port && !(share && s->shared)) return true;
    }
    return false;
}
/* a random one: with a port to guess, an answer to a name lookup is harder to forge */
static uint16_t free_port(void)
{
    for (int k = 0; k < 256; k++) {
        uint16_t p = (uint16_t)(UDP_EPHEMERAL_BASE + random_u32() % UDP_EPHEMERAL_COUNT);
        if (!port_taken(p, NULL, false)) return p;
    }
    return 0;
}

int udp_socket_create(void)
{
    uint8_t *ring = (uint8_t *)kmalloc(UDP_RX_BUF_SIZE);
    if (!ring) return -12;                                /* -ENOMEM */
    int r = -23;                                          /* -ENFILE */
    uint64_t fl = spin_lock_irqsave(&g_udp_lock);
    uint16_t port = free_port();
    for (uint32_t i = 0; port && i < UDP_MAX_SOCKETS; i++) {
        UdpSocket *s = g_socks[i];
        if (!s) {
            s = (UdpSocket *)kmalloc(sizeof(UdpSocket));
            if (!s) { r = -12; break; }
            memset(s, 0, sizeof *s);
            g_socks[i] = s;
            if (i >= g_top) g_top = i + 1;
        }
        if (s->in_use || s->users) continue;
        s->shared = false;
        s->refs = 1;
        s->port = port;
        s->remote_ip = 0; s->remote_port = 0;
        s->ring = ring; ring = NULL;
        s->head = s->used = 0;
        s->in_use = true;
        r = (int)i;
        break;
    }
    spin_unlock_irqrestore(&g_udp_lock, fl);
    if (ring) kfree(ring);
    return r;
}

void udp_socket_ref(int idx)
{
    uint64_t fl = spin_lock_irqsave(&g_udp_lock);
    UdpSocket *s = get(idx);
    if (s) s->refs++;
    spin_unlock_irqrestore(&g_udp_lock, fl);
}

void udp_socket_unref(int idx)
{
    uint8_t *ring = NULL;
    uint64_t fl = spin_lock_irqsave(&g_udp_lock);
    UdpSocket *s = get(idx);
    if (s && --s->refs == 0) {
        s->in_use = false;
        s->used = 0;
        ring = s->ring;
        s->ring = NULL;
        waitqueue_wake_all(&s->wq);
    }
    spin_unlock_irqrestore(&g_udp_lock, fl);
    if (ring) kfree(ring);
}

int udp_socket_bind(int idx, uint16_t port, bool share)
{
    int r = 0;
    uint64_t fl = spin_lock_irqsave(&g_udp_lock);
    UdpSocket *s = get(idx);
    if (!s) r = -9;
    else if (port && port_taken(port, s, share)) r = -98;   /* -EADDRINUSE */
    else if (port) { s->port = port; s->shared = share; }
    spin_unlock_irqrestore(&g_udp_lock, fl);
    return r;
}

void udp_socket_connect(int idx, uint32_t ip, uint16_t port)
{
    uint64_t fl = spin_lock_irqsave(&g_udp_lock);
    UdpSocket *s = get(idx);
    if (s) { s->remote_ip = ip; s->remote_port = ip ? port : 0; }
    spin_unlock_irqrestore(&g_udp_lock, fl);
}

int udp_socket_sendto(int idx, const void *data, uint32_t len, uint32_t ip, uint16_t port)
{
    UdpSocket *s = get(idx);
    if (!s) return -9;
    if (!ip) { ip = s->remote_ip; port = s->remote_port; }
    if (!ip) return -89;                                  /* -EDESTADDRREQ */
    if (len > UDP_MAX_PAYLOAD) return -90;                /* -EMSGSIZE */
    if ((ip & 0xFF) == 127 || (net_get_ip() && ip == net_get_ip())) {   /* this machine */
        udp_socket_deliver(ip, s->port, port, data, len);
        return (int)len;
    }
    if (!net_get_ip()) return -101;                       /* -ENETUNREACH */
    return net_send_udp(ip, s->port, port, data, len) ? (int)len : -113;   /* -EHOSTUNREACH */
}

int udp_socket_recvfrom(int idx, void *buf, uint32_t max, uint32_t *ip, uint16_t *port,
                        bool nonblock, bool peek, uint32_t *full)
{
    uint8_t *k = (uint8_t *)kmalloc(2048);                /* (a user's page may fault: not under the lock) */
    if (!k) return -12;
    Head h = { 0, 0, 0, 0 };
    int r = 0;
    uint64_t fl = spin_lock_irqsave(&g_udp_lock);
    UdpSocket *s = get(idx);
    if (!s) r = -9;
    else {
        s->users++;
        while (!s->used && !r) {
            if (!s->in_use) r = -9;
            else if (nonblock) r = -11;                   /* -EAGAIN */
            else if (sched_dying() || signal_actionable(sched_current())) r = -4;   /* -EINTR */
            else {
                waitqueue_wait_locked(&s->wq, timer_get_ms() + 5000, &g_udp_lock);
                spin_lock(&g_udp_lock);
            }
        }
        if (!r) {
            ring_out(s, s->head, &h, sizeof h);
            ring_out(s, s->head + sizeof h, k, h.len);
            if (!peek) {
                uint32_t n = (uint32_t)sizeof h + h.len;
                s->head = (s->head + n) % UDP_RX_BUF_SIZE;
                s->used -= n;
            }
        }
        s->users--;
    }
    spin_unlock_irqrestore(&g_udp_lock, fl);
    if (!r) {
        uint32_t n = h.len < max ? h.len : max;           /* what does not fit is dropped, as on Linux */
        r = n && copy_out_any(buf, k, n) != 0 ? -14 : (int)n;
        if (ip) *ip = h.ip;
        if (port) *port = h.port;
        if (full) *full = h.len;
    }
    kfree(k);
    return r;
}

bool udp_socket_readable(int idx) { UdpSocket *s = get(idx); return s && s->used; }

uint32_t udp_socket_avail(int idx)
{
    Head h = { 0, 0, 0, 0 };
    uint64_t fl = spin_lock_irqsave(&g_udp_lock);
    UdpSocket *s = get(idx);
    if (s && s->used) ring_out(s, s->head, &h, sizeof h);
    spin_unlock_irqrestore(&g_udp_lock, fl);
    return h.len;
}

WaitQueue *udp_socket_wq(int idx) { UdpSocket *s = get(idx); return s ? &s->wq : NULL; }
uint16_t udp_socket_local_port(int idx) { UdpSocket *s = get(idx); return s ? s->port : 0; }

bool udp_socket_remote(int idx, uint32_t *ip, uint16_t *port)
{
    UdpSocket *s = get(idx);
    if (!s || !s->remote_ip) return false;
    *ip = s->remote_ip;
    *port = s->remote_port;
    return true;
}

bool udp_socket_deliver(uint32_t src_ip, uint16_t src_port,
                        uint16_t dst_port, const void *data, uint32_t len)
{
    bool found = false;
    if (len > 2048) return false;
    uint64_t fl = spin_lock_irqsave(&g_udp_lock);
    for (uint32_t i = 0; i < g_top; i++) {
        UdpSocket *s = g_socks[i];
        if (!s || !s->in_use || s->port != dst_port) continue;
        if (s->remote_ip && (s->remote_ip != src_ip || s->remote_port != src_port)) continue;
        found = true;
        Head h = { len, src_ip, src_port, 0 };
        if (UDP_RX_BUF_SIZE - s->used < sizeof h + len) break;   /* full: dropped, as UDP may */
        ring_in(s, s->head + s->used, &h, sizeof h);
        ring_in(s, s->head + s->used + sizeof h, data, len);
        s->used += (uint32_t)sizeof h + len;
        waitqueue_wake_all(&s->wq);
        waitqueue_wake_all(&g_poll_any_wq);
        break;
    }
    spin_unlock_irqrestore(&g_udp_lock, fl);
    return found;
}
