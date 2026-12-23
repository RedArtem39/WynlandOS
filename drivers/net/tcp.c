/*
 * WynlandOS - TCP
 *
 * As on Linux, a system call never waits for the network unless it is
 * asked to: connect() sends the SYN, send() copies into the send ring,
 * close() leaves the rest to the kernel, and the timer tick (net_poll())
 * does the handshake, the retransmissions, congestion control and the
 * closing. All three used to wait inside the call, nonblocking or not --
 * up to 15 s for a dead address, a round trip for every send -- and a
 * browser does all its sockets from one thread.
 *
 * Copyright (C) 2026 Red_Artem39. GPL-2.0-or-later.
 */

#include <wynland/random.h>
#include <wynland/sched.h>
#include <wynland/tcp.h>
#include <wynland/unix_socket.h>
#include <wynland/net.h>
#include <wynland/types.h>
#include <wynland/heap.h>
#include <wynland/spinlock.h>
#include <wynland/usercopy.h>
#include <wynland/signal.h>
#include <wynland/inet_list.h>

extern uint64_t timer_get_ms(void);
extern void     serial_write_string(const char *s);
extern bool     net_send_ipv4_now(uint32_t dst_ip, uint8_t protocol, const void *payload, uint32_t len);
extern uint32_t net_get_ip(void);

enum { E_INTR = 4, E_AGAIN = 11, E_NOMEM = 12, E_FAULT = 14, E_NFILE = 23, E_PIPE = 32, E_NETUNREACH = 101,
       E_CONNRESET = 104, E_ISCONN = 106, E_NOTCONN = 107, E_TIMEDOUT = 110, E_CONNREFUSED = 111,
       E_HOSTUNREACH = 113, E_ALREADY = 114, E_INPROGRESS = 115 };

/* The places are filled as needed and used again; a TcpConnection, once
   allocated, stays (a poller may still sleep on its queue), its rings go. */
static TcpConnection *g_conns[TCP_MAX_CONNECTIONS];
static uint32_t g_top;                    /* places ever used */

/* The connections' state between the receive path -- net_poll() from the
   timer IRQ, on any core -- and the system calls on the others. Taken with
   interrupts off; never across a copy to or from user memory, nor across
   sending (what is to be sent is built under it and sent after). */
static Spinlock g_tcp_lock = SPINLOCK_INIT("tcp");

/* Sequence-number comparisons modulo 2^32: plain < and >= broke when the
   numbers wrapped. */
#define SEQ_LT(a, b)  ((int32_t)((uint32_t)(a) - (uint32_t)(b)) < 0)
#define SEQ_LEQ(a, b) ((int32_t)((uint32_t)(a) - (uint32_t)(b)) <= 0)
#define SEQ_GT(a, b)  SEQ_LT(b, a)
#define SEQ_GEQ(a, b) SEQ_LEQ(b, a)

static inline uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline uint32_t max32(uint32_t a, uint32_t b) { return a > b ? a : b; }

static void wake(TcpConnection *c)
{
    waitqueue_wake_all(&c->wq);
    waitqueue_wake_all(&g_poll_any_wq);
}

/* ============================================================
 * The rings
 * ============================================================ */

/* free receive space: the window (from rcv_nxt; what came past a gap
   lies inside it) */
static uint32_t rx_window(const TcpConnection *c) { return c->rx_size - c->rx_len; }

/* ...as the 16-bit field says it: scaled when both sides agreed (never in
   a SYN), else at most 65535 */
static uint16_t rx_window_field(const TcpConnection *c, bool syn)
{
    uint32_t w = rx_window(c);
    if (c->wscale_ok && !syn) w >>= TCP_RCV_WSCALE;
    return (uint16_t)(w > 65535 ? 65535 : w);
}

/* n bytes into / out of a ring from `pos` (taken modulo its size) */
static void ring_in(uint8_t *ring, uint32_t size, uint32_t pos, const uint8_t *p, uint32_t n)
{
    pos %= size;
    uint32_t first = min32(size - pos, n);
    memcpy(ring + pos, p, first);
    if (n > first) memcpy(ring, p + first, n - first);
}
static void ring_out(const uint8_t *ring, uint32_t size, uint32_t pos, uint8_t *p, uint32_t n)
{
    pos %= size;
    uint32_t first = min32(size - pos, n);
    memcpy(p, ring + pos, first);
    if (n > first) memcpy(p + first, ring, n - first);
}
static void ring_put(TcpConnection *c, uint32_t off, const uint8_t *p, uint32_t n)
{
    ring_in(c->rx_buf, c->rx_size, c->rx_head + off, p, n);
}

/* up to max bytes for the reader: from the ring under the lock a piece at
   a time, copied out (maybe to user memory) without it. -EFAULT when
   nothing could be copied. */
static int64_t ring_read(TcpConnection *c, uint8_t *dst, uint64_t max, bool peek)
{
    uint8_t bounce[2048];
    uint64_t total = 0;
    while (total < max) {
        uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
        uint32_t skip = peek ? (uint32_t)total : 0;
        uint32_t have = c->rx_len > skip ? c->rx_len - skip : 0;
        uint32_t n = min32(have, max - total < sizeof bounce ? (uint32_t)(max - total) : (uint32_t)sizeof bounce);
        if (n) {
            ring_out(c->rx_buf, c->rx_size, c->rx_head + skip, bounce, n);
            if (!peek) { c->rx_head = (c->rx_head + n) % c->rx_size; c->rx_len -= n; }
        }
        spin_unlock_irqrestore(&g_tcp_lock, fl);
        if (!n) break;
        if (copy_out_any(dst + total, bounce, n) != 0) return total ? (int64_t)total : -E_FAULT;   /* (the page went away: what was taken is lost) */
        total += n;
    }
    return (int64_t)total;
}

/* a ring of twice the size: all of it from its first byte, what came past
   a gap too. (The size as the caller saw it: another one may have grown or
   freed it meanwhile.) */
static bool ring_double(uint8_t **buf, uint32_t *size, uint32_t *head, uint32_t seen)
{
    uint8_t *fresh = (uint8_t *)kmalloc(2 * seen), *old = fresh;
    if (!fresh) return false;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    if (*buf && *size == seen) {
        memcpy(fresh, *buf + *head, seen - *head);
        memcpy(fresh + seen - *head, *buf, *head);
        old = *buf;
        *buf = fresh; *size = 2 * seen; *head = 0;
    }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    kfree(old);
    return old != fresh;
}

/* The reader took n more bytes: a download that goes on gets a ring, and
   so a window, twice as large each time it took two of it. (Only when the
   peer understands a window past 64 KB.) */
static void ring_grow(TcpConnection *c, uint32_t n)
{
    uint32_t size = c->rx_size;
    c->rx_since += n;
    if (!c->wscale_ok || !size || size >= TCP_RX_BUF_MAX || c->rx_since < 2 * size) return;
    c->rx_since = 0;
    ring_double(&c->rx_buf, &c->rx_size, &c->rx_head, size);
}

/* ============================================================
 * TCP checksum — with IPv4 pseudo-header
 *
 * pseudo-header: src_ip(4) + dst_ip(4) + zero(1) + proto(1) + tcp_len(2)
 * followed by the TCP header + data.
 * ============================================================ */

static uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip,
                             const void *tcp_data, uint32_t tcp_len)
{
    uint8_t pseudo[12];
    uint32_t sum = 0;
    uint32_t i;
    const uint8_t *p;

    /* Build pseudo-header (already in network byte order) */
    memcpy(&pseudo[0], &src_ip, 4);
    memcpy(&pseudo[4], &dst_ip, 4);
    pseudo[8]  = 0;
    pseudo[9]  = IP_PROTO_TCP;
    pseudo[10] = (uint8_t)(tcp_len >> 8);
    pseudo[11] = (uint8_t)(tcp_len & 0xFF);

    /* Sum pseudo-header */
    p = pseudo;
    for (i = 0; i + 1 < 12; i += 2) {
        uint16_t word = (uint16_t)((uint16_t)p[i] << 8 | p[i + 1]);
        sum += word;
    }

    /* Sum TCP header + data */
    p = (const uint8_t *)tcp_data;
    for (i = 0; i + 1 < tcp_len; i += 2) {
        uint16_t word = (uint16_t)((uint16_t)p[i] << 8 | p[i + 1]);
        sum += word;
    }
    if (tcp_len & 1) {
        sum += (uint16_t)p[tcp_len - 1] << 8;
    }

    /* Fold 32-bit sum to 16 bits */
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }

    return (uint16_t)~sum;
}

/* ============================================================
 * Places
 * ============================================================ */

static TcpConnection *find_connection(uint32_t src_ip, uint16_t src_port, uint16_t dst_port)
{
    for (uint32_t i = 0; i < g_top; i++) {
        TcpConnection *c = g_conns[i];
        if (c && c->in_use && c->local_port == dst_port && c->remote_port == src_port && c->remote_ip == src_ip) return c;
    }
    return NULL;
}

/* A random free local port. The old counter was predictable. (g_tcp_lock) */
static uint16_t pick_local_port(void)
{
    for (int tries = 0; tries < 256; tries++) {
        uint16_t p = (uint16_t)(TCP_EPHEMERAL_BASE + random_u32() % (65536 - TCP_EPHEMERAL_BASE));
        bool used = false;
        for (uint32_t i = 0; i < g_top && !used; i++)
            used = g_conns[i] && g_conns[i]->in_use && g_conns[i]->local_port == p;
        if (!used) return p;
    }
    return 0;
}

/* a place, cleared and in use, one reference; NULL: none */
static TcpConnection *conn_new(void)
{
    uint8_t *ring = (uint8_t *)kmalloc(TCP_RX_BUF_SIZE);
    if (!ring) return NULL;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    TcpConnection *c = NULL;
    uint32_t i = 0;
    for (; i < TCP_MAX_CONNECTIONS; i++) {
        c = g_conns[i];
        if (!c) {
            c = (TcpConnection *)kmalloc(sizeof(TcpConnection));
            if (!c) break;
            memset(c, 0, sizeof *c);
            g_conns[i] = c;
            if (i >= g_top) g_top = i + 1;
            break;
        }
        if (!c->in_use && !c->users) break;
        c = NULL;
    }
    if (c) {
        WaitQueue wq = c->wq;             /* (someone may still be on it) */
        memset(c, 0, sizeof *c);
        c->wq = wq;
        c->idx = i;
        c->refs = 1;
        c->in_use = true;
        c->rx_buf = ring;
        c->rx_size = TCP_RX_BUF_SIZE;
        c->snd_mss = 536;                 /* until the peer says */
        c->rto = 1000;
        c->ssthresh = TCP_TX_BUF_MAX;
    }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    if (!c) { kfree(ring); serial_write_string("[TCP] no memory or place for a connection\n"); }
    return c;
}

/* The connection is over (g_tcp_lock). The place is free once no file holds
   it: until then the reader may take what came, and the error. */
static void conn_over(TcpConnection *c, int err)
{
    if (err && !c->err) c->err = err;
    c->state = TCP_STATE_CLOSED;
    c->rto_at = c->expire = 0;
    c->out_due = c->rexmit = false;
    c->ack_due = 0;
    if (c->tx_buf) kfree(c->tx_buf);
    c->tx_buf = NULL;
    c->tx_size = c->tx_head = c->tx_len = 0;
    if (!c->refs) {
        if (c->rx_buf) kfree(c->rx_buf);
        c->rx_buf = NULL;
        c->rx_size = c->rx_head = c->rx_len = 0;
        c->in_use = false;
    }
    wake(c);
}

/* our address is another one now (a new lease, another network): what was
   sent from the old one is never answered -- said at once, not after
   minutes of sending into the void */
void tcp_addr_changed(uint32_t ip)
{
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    for (int i = 0; i < TCP_MAX_CONNECTIONS; i++) {
        TcpConnection *c = g_conns[i];
        if (!c || !c->in_use || c->state == TCP_STATE_CLOSED) continue;
        if (c->local_ip == ip || (c->local_ip & 0xFF) == 127) continue;
        conn_over(c, E_TIMEDOUT);
    }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
}

/* the connection of an open file for a system call's length; let go with put() */
static TcpConnection *hold(int idx)
{
    TcpConnection *c = NULL;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    if (idx >= 0 && idx < TCP_MAX_CONNECTIONS && g_conns[idx] && g_conns[idx]->in_use) { c = g_conns[idx]; c->users++; }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    return c;
}
static void put(TcpConnection *c)
{
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    c->users--;
    spin_unlock_irqrestore(&g_tcp_lock, fl);
}

/* ============================================================
 * Sending
 * ============================================================ */

#define TCP_SEG_MAX (sizeof(TcpHeader) + 40 + TCP_MSS)

/* a segment of `len` bytes of the send ring from `off` into seg (g_tcp_lock) */
static uint32_t build(TcpConnection *c, uint8_t flags, uint32_t seq, uint32_t off, uint32_t len, uint8_t *seg)
{
    TcpHeader *t = (TcpHeader *)seg;
    uint8_t *opt = seg + sizeof(TcpHeader);
    uint32_t ol = 0;
    bool syn = (flags & TCP_FLAG_SYN) != 0;

    if (syn) {
        /* our MSS (a full Ethernet frame: without it the peer sends 536-byte
           segments), our window's shift, SACK welcome */
        opt[ol++] = 2; opt[ol++] = 4; opt[ol++] = (uint8_t)(TCP_MSS >> 8); opt[ol++] = (uint8_t)(TCP_MSS & 0xFF);
        opt[ol++] = 1; opt[ol++] = 3; opt[ol++] = 3; opt[ol++] = TCP_RCV_WSCALE;
        opt[ol++] = 1; opt[ol++] = 1; opt[ol++] = 4; opt[ol++] = 2;
    } else if (c->sack_ok && c->ooo_n && !len && (flags & TCP_FLAG_ACK)) {
        /* what we hold past the gap: the peer resends only what is missing
           (not beside data: a full segment has no room for them) */
        uint32_t blocks = c->ooo_n < 4 ? c->ooo_n : 4;
        opt[ol++] = 1; opt[ol++] = 1; opt[ol++] = 5; opt[ol++] = (uint8_t)(2 + 8 * blocks);
        for (uint32_t k = 0; k < blocks; k++) {
            uint32_t s = htonl(c->ooo_s[k]), e = htonl(c->ooo_e[k]);
            memcpy(opt + ol, &s, 4); memcpy(opt + ol + 4, &e, 4);
            ol += 8;
        }
    }
    t->src_port    = htons(c->local_port);
    t->dst_port    = htons(c->remote_port);
    t->seq_num     = htonl(seq);
    t->ack_num     = htonl(c->rcv_nxt);
    t->data_offset = (uint8_t)(((sizeof(TcpHeader) + ol) / 4) << 4);
    t->flags       = flags;
    t->window      = htons(rx_window_field(c, syn));
    t->checksum    = 0;
    t->urgent_ptr  = 0;
    if (flags & TCP_FLAG_ACK) c->ack_due = 0;
    c->adv_wnd     = rx_window(c);
    c->wnd_small   = rx_window(c) < TCP_MSS;
    if (len) ring_out(c->tx_buf, c->tx_size, c->tx_head + off, opt + ol, len);
    uint32_t total = (uint32_t)sizeof(TcpHeader) + ol + len;
    t->checksum = htons(tcp_checksum(c->local_ip, c->remote_ip, seg, total));
    return total;
}

/* a segment without data, from outside the receive path */
static bool send_bare(TcpConnection *c, uint8_t flags, uint32_t seq)
{
    uint8_t seg[sizeof(TcpHeader) + 40];
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    uint32_t n = c->in_use ? build(c, flags, seq, 0, 0, seg) : 0, ip = c->remote_ip;
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    return n && net_send_ipv4_now(ip, IP_PROTO_TCP, seg, n);
}

/* From the receive path (the lock held): what it answers with is only
   built here; tcp_handle_packet() sends it once the lock is gone. One a
   packet -- a later one replaces it (it acknowledges as much or more). */
static uint8_t  g_ack_buf[sizeof(TcpHeader) + 40];
static uint32_t g_ack_len, g_ack_ip;
static void answer(TcpConnection *c, uint8_t flags)
{
    g_ack_len = build(c, flags, c->snd_nxt, 0, 0, g_ack_buf);
    g_ack_ip = c->remote_ip;
}

static void rto_arm(TcpConnection *c) { c->rto_at = timer_get_ms() + c->rto; }

/* The next segment due into seg, its length; 0: none now. (g_tcp_lock) */
static uint32_t next_segment(TcpConnection *c, uint8_t *seg, uint32_t *seq, uint32_t *len, bool *again)
{
    if (!c->in_use) return 0;
    switch (c->state) {
        case TCP_STATE_ESTABLISHED: case TCP_STATE_CLOSE_WAIT: case TCP_STATE_FIN_WAIT_1:
        case TCP_STATE_CLOSING: case TCP_STATE_LAST_ACK: break;
        default: return 0;
    }
    uint32_t end = c->snd_una + c->tx_len, mss = min32(c->snd_mss, TCP_MSS);
    *again = false;
    if (c->rexmit) {                                     /* the first one not acknowledged, once more */
        c->rexmit = false;
        c->rtt_on = false;                               /* (Karn: which of the two was acknowledged?) */
        if (SEQ_GT(c->snd_max, c->snd_una)) {
            uint32_t n = min32(min32(c->tx_len, mss), c->snd_max - c->snd_una);
            *seq = c->snd_una; *len = n; *again = true;
            return build(c, (uint8_t)(TCP_FLAG_ACK | (n ? TCP_FLAG_PSH : TCP_FLAG_FIN)), c->snd_una, 0, n, seg);
        }
    }
    uint32_t flight = c->snd_nxt - c->snd_una;
    if (SEQ_LT(c->snd_nxt, end)) {
        uint32_t left = end - c->snd_nxt, wnd = min32(c->cwnd, c->snd_wnd);
        uint32_t n = min32(left, mss);
        if (flight + n > wnd) {
            /* no room for a whole one: later, when something is in flight.
               Nothing is: what fits, or with a closed window one byte when
               the timer says so (its answer brings the window) */
            if (flight) return 0;
            n = min32(n, c->snd_wnd);
            if (!n) {
                if (!c->rto_at) { rto_arm(c); return 0; }
                if (timer_get_ms() < c->rto_at) return 0;
                c->rto = min32(c->rto * 2, TCP_RTO_MAX_MS);
                n = 1;
            }
        }
        *seq = c->snd_nxt; *len = n;
        uint32_t got = build(c, TCP_FLAG_PSH | TCP_FLAG_ACK, c->snd_nxt, flight, n, seg);
        c->snd_nxt += n;
        if (SEQ_GT(c->snd_nxt, c->snd_max)) {
            c->snd_max = c->snd_nxt;
            if (!c->rtt_on) { c->rtt_on = true; c->rtt_seq = c->snd_nxt; c->rtt_at = timer_get_ms(); }
        }
        if (!c->rto_at || timer_get_ms() >= c->rto_at) rto_arm(c);
        return got;
    }
    if (c->tx_fin && c->snd_nxt == end) {
        *seq = c->snd_nxt; *len = 1;
        uint32_t got = build(c, TCP_FLAG_FIN | TCP_FLAG_ACK, c->snd_nxt, 0, 0, seg);
        c->snd_nxt++;
        if (SEQ_GT(c->snd_nxt, c->snd_max)) c->snd_max = c->snd_nxt;
        if (!c->rto_at) rto_arm(c);
        return got;
    }
    return 0;
}

/* what the windows let go, up to `most` segments; the rest on the next tick */
static void output(TcpConnection *c, int most)
{
    uint8_t seg[TCP_SEG_MAX];
    for (;;) {
        uint32_t seq = 0, len = 0;
        bool again = false;
        uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
        c->out_due = false;
        uint32_t n = next_segment(c, seg, &seq, &len, &again), ip = c->remote_ip;
        spin_unlock_irqrestore(&g_tcp_lock, fl);
        if (!n) return;
        bool ok = net_send_ipv4_now(ip, IP_PROTO_TCP, seg, n);
        if (ok && --most > 0) continue;
        fl = spin_lock_irqsave(&g_tcp_lock);
        if (!ok) {                                       /* the card's queue is full: not sent */
            if (again) c->rexmit = true;
            else if (c->snd_nxt == seq + len && SEQ_LEQ(c->snd_una, seq)) c->snd_nxt = seq;
        }
        c->out_due = c->in_use && c->state != TCP_STATE_CLOSED;
        spin_unlock_irqrestore(&g_tcp_lock, fl);
        return;
    }
}

/* ============================================================
 * The system calls' side
 * ============================================================ */

void tcp_init(void) { serial_write_string("[TCP] TCP subsystem initialised\n"); }

int tcp_open(uint32_t remote_ip, uint16_t remote_port)
{
    if (!net_get_ip()) return -E_NETUNREACH;
    TcpConnection *c = conn_new();
    if (!c) return -E_NOMEM;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    c->local_ip    = net_get_ip();
    c->local_port  = pick_local_port();
    c->remote_ip   = remote_ip;
    c->remote_port = remote_port;
    /* a random first number (RFC 6528): a counter let anyone guess them
       and inject into or reset the connection */
    c->snd_iss = c->snd_una = random_u32();
    c->snd_nxt = c->snd_max = c->snd_iss + 1;            /* the SYN takes one */
    c->state   = TCP_STATE_SYN_SENT;
    c->expire  = timer_get_ms();
    c->rto_at  = c->expire + 50;                         /* (the timer thinks it is not sent yet) */
    int idx = (int)c->idx;
    bool port = c->local_port != 0;
    if (!port) { c->refs = 0; conn_over(c, 0); }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    if (!port) return -99;                               /* -EADDRNOTAVAIL */
    if (send_bare(c, TCP_FLAG_SYN, c->snd_iss)) {
        fl = spin_lock_irqsave(&g_tcp_lock);
        if (c->state == TCP_STATE_SYN_SENT) {
            c->syn_sent = true;
            c->rtt_at = timer_get_ms();
            c->rto_at = c->rtt_at + c->rto;
        }
        spin_unlock_irqrestore(&g_tcp_lock, fl);
    }
    return idx;
}

/* asleep on the connection until something changes (g_tcp_lock held with
   interrupts off, and again on return): false when the caller must leave */
static bool sleep_on(TcpConnection *c)
{
    if (sched_dying() || signal_actionable(sched_current())) return false;
    waitqueue_wait_locked(&c->wq, timer_get_ms() + 5000, &g_tcp_lock);
    spin_lock(&g_tcp_lock);
    return true;
}

int tcp_connect_result(int idx, bool wait)
{
    TcpConnection *c = hold(idx);
    if (!c) return -E_NOTCONN;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    int r = 0;
    while (c->state == TCP_STATE_SYN_SENT && wait && !r) if (!sleep_on(c)) r = -E_INTR;
    if (!r) {
        if (c->state == TCP_STATE_SYN_SENT) { r = c->told ? -E_ALREADY : -E_INPROGRESS; c->told = true; }
        else if (c->err) { r = -c->err; c->err = 0; }
        else if (c->state == TCP_STATE_CLOSED && !c->rx_len && !c->fin_received) r = -E_CONNREFUSED;
        else r = wait ? 0 : -E_ISCONN;
    }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    put(c);
    return r;
}

void tcp_ref(int idx)
{
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    if (idx >= 0 && idx < TCP_MAX_CONNECTIONS && g_conns[idx] && g_conns[idx]->in_use) g_conns[idx]->refs++;
    spin_unlock_irqrestore(&g_tcp_lock, fl);
}

/* our side will send no more: the FIN after what is queued (g_tcp_lock) */
static void send_fin(TcpConnection *c)
{
    if (c->tx_fin) return;
    if (c->state == TCP_STATE_ESTABLISHED) c->state = TCP_STATE_FIN_WAIT_1;
    else if (c->state == TCP_STATE_CLOSE_WAIT) c->state = TCP_STATE_LAST_ACK;
    else return;
    c->tx_fin = true;
}

/* The last file on it closed: what was sent still arrives, then the FIN;
   nobody waits. Data nobody read: the peer hears of it (RST), as on Linux. */
void tcp_unref(int idx)
{
    TcpConnection *c = NULL;
    uint32_t n = 0, ip = 0;
    uint8_t seg[sizeof(TcpHeader) + 40];
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    if (idx >= 0 && idx < TCP_MAX_CONNECTIONS && g_conns[idx] && g_conns[idx]->in_use && g_conns[idx]->refs) c = g_conns[idx];
    if (c && --c->refs == 0) {
        c->users++;
        if (c->state == TCP_STATE_CLOSED || c->state == TCP_STATE_SYN_SENT) conn_over(c, 0);
        else if (c->rx_len) {
            n = build(c, TCP_FLAG_RST | TCP_FLAG_ACK, c->snd_nxt, 0, 0, seg);
            ip = c->remote_ip;
            conn_over(c, 0);
        } else {
            send_fin(c);
            if (c->rx_buf) kfree(c->rx_buf);             /* (data that comes now is answered by RST) */
            c->rx_buf = NULL;
            c->expire = timer_get_ms() + (c->state == TCP_STATE_TIME_WAIT ? TCP_TIME_WAIT_MS : TCP_FIN_WAIT_MS);
        }
    } else c = NULL;
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    if (!c) return;
    if (n) net_send_ipv4_now(ip, IP_PROTO_TCP, seg, n);
    else output(c, 64);
    put(c);
}

int tcp_sock_shutdown(int idx, int how)
{
    TcpConnection *c = hold(idx);
    if (!c) return -E_NOTCONN;
    int r = 0;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    if (how < 0 || how > 2) r = -22;                     /* -EINVAL */
    else if (c->state == TCP_STATE_CLOSED || c->state == TCP_STATE_SYN_SENT) r = -E_NOTCONN;
    else {
        if (how != 1) c->rd_shut = true;
        if (how != 0) send_fin(c);
        wake(c);
    }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    if (!r) output(c, 64);
    put(c);
    return r;
}

static uint32_t tx_space(const TcpConnection *c) { return c->tx_buf ? c->tx_size - c->tx_len : TCP_TX_BUF_SIZE; }

/* room for more to send, or 0: the ring made at the first send, and twice
   as large when all of it is on its way */
static uint32_t tx_room(TcpConnection *c)
{
    uint32_t size = c->tx_size;
    if (!size) {
        uint8_t *b = (uint8_t *)kmalloc(TCP_TX_BUF_SIZE);
        if (!b) return 0;
        uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
        if (!c->tx_buf && c->state != TCP_STATE_CLOSED) { c->tx_buf = b; c->tx_size = TCP_TX_BUF_SIZE; b = NULL; }
        spin_unlock_irqrestore(&g_tcp_lock, fl);
        if (b) kfree(b);
    } else if (c->tx_len == size && size < TCP_TX_BUF_MAX && c->cwnd > size / 2) {
        ring_double(&c->tx_buf, &c->tx_size, &c->tx_head, size);
    }
    return c->tx_size - c->tx_len;
}

int64_t tcp_sock_send(int idx, const void *buf, uint64_t len, bool nonblock)
{
    TcpConnection *c = hold(idx);
    if (!c) return -E_NOTCONN;
    const uint8_t *p = (const uint8_t *)buf;
    uint8_t bounce[2048];
    uint64_t done = 0;
    int64_t r = 0;
    uint32_t held = 0;                                   /* copied and not offered to the peer yet */
    while (done < len) {
        uint32_t room = tx_room(c);
        uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
        bool open = (c->state == TCP_STATE_ESTABLISHED || c->state == TCP_STATE_CLOSE_WAIT) && !c->tx_fin;
        if (!open && c->state != TCP_STATE_SYN_SENT) {
            r = c->err ? -c->err : -E_PIPE;
            if (!done) c->err = 0;
            spin_unlock_irqrestore(&g_tcp_lock, fl);
            break;
        }
        if (!open || !room) {
            spin_unlock_irqrestore(&g_tcp_lock, fl);
            if (held) { output(c, 1 << 20); held = 0; continue; }
            fl = spin_lock_irqsave(&g_tcp_lock);
            if (open && c->tx_buf && tx_space(c)) { spin_unlock_irqrestore(&g_tcp_lock, fl); continue; }
            if (nonblock) { c->nospace = true; c->edge = false; r = -E_AGAIN; }
            else if (c->state != TCP_STATE_CLOSED && !sleep_on(c)) r = -E_INTR;
            spin_unlock_irqrestore(&g_tcp_lock, fl);
            if (r) break;
            continue;
        }
        spin_unlock_irqrestore(&g_tcp_lock, fl);
        uint32_t n = min32(room, len - done < sizeof bounce ? (uint32_t)(len - done) : (uint32_t)sizeof bounce);
        if (copy_in_any(bounce, p + done, n) != 0) { r = -E_FAULT; break; }
        fl = spin_lock_irqsave(&g_tcp_lock);
        if (c->tx_buf && !c->tx_fin) {
            n = min32(n, c->tx_size - c->tx_len);        /* (another sender may have been quicker) */
            ring_in(c->tx_buf, c->tx_size, c->tx_head + c->tx_len, bounce, n);
            c->tx_len += n;
        } else n = 0;
        spin_unlock_irqrestore(&g_tcp_lock, fl);
        done += n; held += n;
        if (held >= 32768) { output(c, 1 << 20); held = 0; }
    }
    if (held) output(c, 1 << 20);
    put(c);
    return done ? (int64_t)done : r;
}

int64_t tcp_sock_recv(int idx, void *buf, uint64_t len, bool nonblock, bool peek)
{
    TcpConnection *c = hold(idx);
    if (!c) return -E_NOTCONN;
    int64_t r;
    uint64_t fl;
again:
    r = 1;
    fl = spin_lock_irqsave(&g_tcp_lock);
    while (!c->rx_len && len) {
        if (c->err) { r = -c->err; c->err = 0; break; }
        if (c->fin_received || c->rd_shut || c->state == TCP_STATE_CLOSED) { r = 0; break; }
        if (nonblock) { r = -E_AGAIN; break; }
        if (!sleep_on(c)) { r = -E_INTR; break; }
    }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    if (r > 0) {
        r = ring_read(c, (uint8_t *)buf, len, peek);
        if (!r && len) goto again;                       /* (another reader was quicker) */
        if (r > 0 && !peek) {
            ring_grow(c, (uint32_t)r);
            /* tell the peer once the window has opened by a good part (a
               quarter of the ring), or from below an MSS -- not on every
               read (an ACK per read was as many packets as the data) */
            uint32_t w = rx_window(c);
            if (!c->fin_received && c->state != TCP_STATE_CLOSED &&
                (c->wnd_small ? w >= 2 * TCP_MSS : w >= c->adv_wnd + c->rx_size / 4))
                send_bare(c, TCP_FLAG_ACK, c->snd_nxt);
        }
    }
    put(c);
    return r;
}

int tcp_sock_error(int idx)
{
    TcpConnection *c = hold(idx);
    if (!c) return 0;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    int e = c->err;
    c->err = 0;
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    put(c);
    return e;
}

uint32_t tcp_sock_avail(int idx)
{
    TcpConnection *c = hold(idx);
    if (!c) return 0;
    uint32_t n = c->rx_len;
    put(c);
    return n;
}

uint32_t tcp_sock_poll(int idx, WaitQueue **wq)
{
    enum { IN = 1, OUT = 4, ERR = 8, HUP = 0x10, RDHUP = 0x2000 };
    TcpConnection *c = hold(idx);
    if (!c) return HUP;
    uint32_t r = 0;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    if (c->err) r |= ERR | IN | OUT;
    if (c->state == TCP_STATE_CLOSED) r |= HUP | IN | OUT | RDHUP;
    else if (c->state != TCP_STATE_SYN_SENT) {
        if (c->rx_len || c->fin_received || c->rd_shut) r |= IN;
        if (c->fin_received || c->rd_shut) r |= RDHUP;
        if (c->fin_received && c->tx_fin) r |= HUP;
        /* room for a good part (a third), as on Linux: not for each segment */
        if (c->tx_fin || tx_space(c) >= (c->tx_buf ? c->tx_size : TCP_TX_BUF_SIZE) / 3) r |= OUT;
    }
    if (wq) *wq = &c->wq;
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    put(c);
    return r;
}

bool tcp_sock_edge(int idx)
{
    TcpConnection *c = hold(idx);
    if (!c) return false;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    bool e = c->edge;
    c->edge = false;
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    put(c);
    return e;
}

bool tcp_sock_name(int idx, bool peer, uint32_t *ip, uint16_t *port)
{
    TcpConnection *c = hold(idx);
    if (!c) return false;
    bool ok = !peer || (c->state != TCP_STATE_SYN_SENT && c->state != TCP_STATE_CLOSED);
    *ip = peer ? c->remote_ip : c->local_ip;
    *port = peer ? c->remote_port : c->local_port;
    put(c);
    return ok;
}

TcpConnection *tcp_connect(uint32_t remote_ip, uint16_t remote_port)
{
    int idx = tcp_open(remote_ip, remote_port);
    if (idx < 0) return NULL;
    if (tcp_connect_result(idx, true) < 0) { tcp_unref(idx); return NULL; }
    return g_conns[idx];
}
int  tcp_send(TcpConnection *c, const void *data, uint32_t len)
{
    int64_t r = c ? tcp_sock_send((int)c->idx, data, len, false) : -1;
    return r < 0 ? -1 : (int)r;
}
int  tcp_recv(TcpConnection *c, void *buf, uint32_t max_len)
{
    /* the kernel's own (the time zone, at boot): 20 s of silence are enough --
       it waited for ever, and the network's thread with it */
    extern void sched_sleep_ms(uint64_t ms);
    extern uint64_t timer_get_ms(void);
    uint64_t until = timer_get_ms() + 20000;
    int64_t r;
    while ((r = c ? tcp_sock_recv((int)c->idx, buf, max_len, true, false) : -1) == -11 && timer_get_ms() < until)
        sched_sleep_ms(5);
    return r < 0 ? -1 : (int)r;
}
void tcp_close(TcpConnection *c) { if (c) tcp_unref((int)c->idx); }

/* ============================================================
 * The timer tick
 * ============================================================ */

/* the connection's timers (g_tcp_lock); true: its SYN is to be sent */
static bool timers(TcpConnection *c, uint64_t now)
{
    if (c->state == TCP_STATE_CLOSED) return false;
    if (c->state == TCP_STATE_TIME_WAIT || (c->state == TCP_STATE_FIN_WAIT_2 && !c->refs)) {
        if (now >= c->expire) conn_over(c, 0);
        return false;
    }
    if (!c->rto_at || now < c->rto_at) return false;
    if (c->state == TCP_STATE_SYN_SENT) {
        if (!c->syn_sent) {                              /* the gateway's (or the host's) address is not known */
            if (now - c->expire > 3000) { conn_over(c, E_HOSTUNREACH); return false; }
            c->rto_at = now + 50;
            return true;
        }
        if (++c->retries > TCP_SYN_RETRIES) { conn_over(c, E_TIMEDOUT); return false; }
        c->rto *= 2;
        c->rto_at = now + c->rto;
        return true;
    }
    if (c->snd_max == c->snd_una) {                      /* nothing in flight: a closed window's probe */
        if (c->tx_len) c->out_due = true;                /* (next_segment() sends it) */
        else c->rto_at = 0;
        return false;
    }
    /* no answer in time: from the oldest byte again, one segment at first.
       (A peer that answers probes with a closed window is not gone.) */
    if (++c->retries > (c->refs ? TCP_RETRIES : TCP_ORPHAN_RETRIES)) { conn_over(c, E_TIMEDOUT); return false; }
    uint32_t mss = min32(c->snd_mss, TCP_MSS);
    c->ssthresh = max32((c->snd_max - c->snd_una) / 2, 2 * mss);
    c->cwnd = mss;
    c->recovering = false;
    c->dupacks = 0;
    c->rtt_on = false;
    c->snd_nxt = c->snd_una;
    c->rto = min32(c->rto * 2, TCP_RTO_MAX_MS);
    c->rto_at = now + c->rto;
    if (!c->snd_wnd) c->rexmit = true;
    c->out_due = true;
    return false;
}

void tcp_poll_done(bool any)
{
    static uint64_t last;
    uint64_t now = timer_get_ms();
    if (!any && now == last) return;
    last = now;
    for (uint32_t i = 0; i < g_top; i++) {
        TcpConnection *c = g_conns[i];
        if (!c || !c->in_use) continue;
        bool due = (c->rto_at && now >= c->rto_at) || (c->expire && now >= c->expire);
        if (!due && !c->out_due && !c->ack_due) continue;
        uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
        bool syn = c->in_use && due && timers(c, now), out = c->out_due;
        spin_unlock_irqrestore(&g_tcp_lock, fl);
        if (syn && send_bare(c, TCP_FLAG_SYN, c->snd_iss) && !c->syn_sent) {
            c->syn_sent = true;
            c->rtt_at = now;
            c->rto_at = now + c->rto;
        }
        if (out) output(c, 32);
        if (c->ack_due) send_bare(c, TCP_FLAG_ACK, c->snd_nxt);
    }
}

/* ============================================================
 * Receiving
 * ============================================================ */

/* [s, e) into the out-of-order ranges, merged with any it touches; the
   newest first (SACK reports it first). Full: not kept (resent later). */
static void ooo_add(TcpConnection *c, uint32_t s, uint32_t e)
{
    for (uint32_t k = 0; k < c->ooo_n;) {
        if (SEQ_LEQ(c->ooo_s[k], e) && SEQ_LEQ(s, c->ooo_e[k])) {   /* touch or overlap: merge */
            if (SEQ_LT(c->ooo_s[k], s)) s = c->ooo_s[k];
            if (SEQ_GT(c->ooo_e[k], e)) e = c->ooo_e[k];
            c->ooo_n--;
            c->ooo_s[k] = c->ooo_s[c->ooo_n];
            c->ooo_e[k] = c->ooo_e[c->ooo_n];
            continue;
        }
        k++;
    }
    if (c->ooo_n == TCP_OOO_MAX) return;
    for (uint32_t k = c->ooo_n; k > 0; k--) { c->ooo_s[k] = c->ooo_s[k - 1]; c->ooo_e[k] = c->ooo_e[k - 1]; }
    c->ooo_s[0] = s; c->ooo_e[0] = e;
    c->ooo_n++;
}

/* rcv_nxt moved: the ranges it reached join the in-order bytes */
static void ooo_join(TcpConnection *c)
{
    for (bool moved = true; moved;) {
        moved = false;
        for (uint32_t k = 0; k < c->ooo_n; k++) {
            if (SEQ_LEQ(c->ooo_s[k], c->rcv_nxt)) {
                if (SEQ_GT(c->ooo_e[k], c->rcv_nxt)) {
                    uint32_t n = c->ooo_e[k] - c->rcv_nxt;
                    c->rx_len += n;
                    c->rcv_nxt += n;
                }
                c->ooo_n--;
                c->ooo_s[k] = c->ooo_s[c->ooo_n];
                c->ooo_e[k] = c->ooo_e[c->ooo_n];
                moved = true;
                break;
            }
        }
    }
}

/* A segment's data into the ring at its place: what we already have is
   trimmed, what is past the window dropped; bytes past a gap are kept
   (and SACKed) and join the stream once the gap fills -- they used to be
   dropped, so one lost packet on a lossy link (a phone's) cost every
   packet after it and the peer's whole window. The FIN counts once every
   byte before it is in. Returns whether the segment needs an ACK. */
static bool take_data(TcpConnection *c, uint32_t seq, const uint8_t *p, uint32_t len, bool fin)
{
    if (len == 0 && !fin) return false;
    if (SEQ_LT(seq, c->rcv_nxt)) {
        uint32_t skip = c->rcv_nxt - seq;                /* already have these */
        if (skip >= len && !(fin && skip == len)) return true;   /* all old (a resent FIN too) */
        p += skip; len -= skip; seq = c->rcv_nxt;
    }
    uint32_t off = seq - c->rcv_nxt;                     /* past rcv_nxt (0: in order) */
    uint32_t room = rx_window(c);
    if (off >= room && len) return true;                 /* past the window */
    if (off + len > room) { len = room - off; fin = false; }
    if (len) ring_put(c, c->rx_len + off, p, len);
    if (fin && !c->fin_received) { c->fin_pending = true; c->fin_seq = seq + len; }
    if (off == 0) {
        c->rx_len += len;
        c->rcv_nxt += len;
        ooo_join(c);
    } else if (len) {
        ooo_add(c, seq, seq + len);
    }
    if (c->fin_pending && !c->fin_received && c->rcv_nxt == c->fin_seq) {
        c->rcv_nxt += 1;                                 /* FIN takes one number */
        c->fin_received = true;
        c->fin_pending = false;
    }
    return true;
}

/* the SYN-ACK's options: the peer's MSS, window shift, SACK */
static void take_syn_options(TcpConnection *c, const uint8_t *o, uint32_t n)
{
    for (uint32_t i = 0; i < n;) {
        uint8_t k = o[i];
        if (k == 0) break;
        if (k == 1) { i++; continue; }
        if (i + 1 >= n || o[i + 1] < 2 || i + o[i + 1] > n) break;
        uint8_t l = o[i + 1];
        if (k == 2 && l == 4) {
            uint16_t m = (uint16_t)(o[i + 2] << 8 | o[i + 3]);
            if (m >= 64) c->snd_mss = m < TCP_MSS ? m : TCP_MSS;
        } else if (k == 3 && l == 3) {
            c->snd_wscale = o[i + 2] > 14 ? 14 : o[i + 2];
            c->wscale_ok = true;
        } else if (k == 4 && l == 2) {
            c->sack_ok = true;
        }
        i += l;
    }
}

/* a round trip's time, in ms */
static void rtt_sample(TcpConnection *c, uint32_t ms)
{
    if (!c->srtt) { c->srtt = ms * 8 + 1; c->rttvar = ms * 2; }
    else {
        int32_t d = (int32_t)ms - (int32_t)(c->srtt / 8);
        c->srtt = (uint32_t)max32((uint32_t)((int32_t)c->srtt + d), 1);
        if (d < 0) d = -d;
        c->rttvar = (uint32_t)((int32_t)c->rttvar + d - (int32_t)(c->rttvar / 4));
    }
    c->rto = min32(max32(c->srtt / 8 + c->rttvar, TCP_RTO_MIN_MS), TCP_RTO_MAX_MS);
}

/* the ACK and the window of a segment: what is acknowledged leaves the
   send ring, the congestion window follows (NewReno, RFC 6582) */
static void take_ack(TcpConnection *c, uint32_t ack, uint32_t wnd, bool bare)
{
    if (SEQ_GT(ack, c->snd_max) || SEQ_LT(ack, c->snd_una)) return;
    uint32_t mss = min32(c->snd_mss, TCP_MSS);
    bool opened = wnd > c->snd_wnd;
    if (ack != c->snd_una) {
        uint32_t n = ack - c->snd_una, d = min32(n, c->tx_len);
        if (d) c->tx_head = (c->tx_head + d) % c->tx_size;
        c->tx_len -= d;
        if (n > d) c->fin_acked = true;
        c->snd_una = ack;
        if (SEQ_LT(c->snd_nxt, ack)) c->snd_nxt = ack;
        c->retries = 0;
        if (c->rtt_on && SEQ_GEQ(ack, c->rtt_seq)) { c->rtt_on = false; rtt_sample(c, (uint32_t)(timer_get_ms() - c->rtt_at)); }
        else if (c->srtt) c->rto = min32(max32(c->srtt / 8 + c->rttvar, TCP_RTO_MIN_MS), TCP_RTO_MAX_MS);
        if (c->recovering) {
            if (SEQ_GEQ(ack, c->recover)) { c->recovering = false; c->cwnd = c->ssthresh; c->dupacks = 0; }
            else {                                       /* the next hole */
                c->rexmit = true;
                c->cwnd = c->cwnd > n ? c->cwnd - n + mss : mss;
            }
        } else {
            c->dupacks = 0;
            if (c->cwnd < c->ssthresh) c->cwnd += min32(n, 2 * mss);
            else c->cwnd += max32(mss * mss / c->cwnd, 1);
            c->cwnd = min32(c->cwnd, TCP_TX_BUF_MAX);
        }
        c->rto_at = c->snd_una == c->snd_max ? 0 : timer_get_ms() + c->rto;
        if (c->nospace && tx_space(c) >= c->tx_size / 3) { c->nospace = false; c->edge = true; }
    } else if (bare && wnd && wnd == c->snd_wnd && c->snd_max != c->snd_una) {
        if (c->recovering) c->cwnd = min32(c->cwnd + mss, TCP_TX_BUF_MAX);
        else if (++c->dupacks == 3) {
            c->ssthresh = max32((c->snd_max - c->snd_una) / 2, 2 * mss);
            c->cwnd = c->ssthresh + 3 * mss;
            c->recover = c->snd_max;
            c->recovering = c->rexmit = true;
        }
    } else if (!wnd) c->retries = 0;                     /* (a probe's answer: there, but full) */
    c->snd_wnd = wnd;
    if (opened && c->snd_una == c->snd_max) c->rto_at = 0;   /* (the probe's timer) */
    if (c->tx_len || c->tx_fin) c->out_due = true;
}

static void handle_locked(uint32_t src_ip, const uint8_t *data, uint32_t len)
{
    if (len < sizeof(TcpHeader)) return;
    const TcpHeader *t = (const TcpHeader *)data;
    uint32_t seq = ntohl(t->seq_num), ack = ntohl(t->ack_num);
    uint8_t  flags = t->flags;
    uint32_t hdr = (uint32_t)(t->data_offset >> 4) * 4;
    if (hdr < sizeof(TcpHeader) || hdr > len) return;
    const uint8_t *payload = data + hdr;
    uint32_t n = len - hdr;

    TcpConnection *c = find_connection(src_ip, ntohs(t->src_port), ntohs(t->dst_port));
    if (!c || c->state == TCP_STATE_CLOSED) return;

    if (flags & TCP_FLAG_RST) {
        /* RFC 5961: only an RST at exactly the next expected sequence
           number resets (in SYN_SENT: one acknowledging our SYN); one
           elsewhere in the window gets a challenge ACK, the rest are
           dropped. Any RST with the right 4-tuple used to kill the
           connection. */
        if (c->state == TCP_STATE_SYN_SENT) {
            if ((flags & TCP_FLAG_ACK) && ack == c->snd_nxt) conn_over(c, E_CONNREFUSED);
        } else if (seq == c->rcv_nxt) conn_over(c, c->state == TCP_STATE_TIME_WAIT ? 0 : E_CONNRESET);
        else if (SEQ_GT(seq, c->rcv_nxt) && SEQ_LT(seq, c->rcv_nxt + rx_window(c))) answer(c, TCP_FLAG_ACK);
        return;
    }

    if (c->state == TCP_STATE_SYN_SENT) {
        if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) != (TCP_FLAG_SYN | TCP_FLAG_ACK) || ack != c->snd_nxt) return;
        c->rcv_nxt = seq + 1;                            /* the SYN takes one number */
        c->snd_una = ack;
        take_syn_options(c, data + sizeof(TcpHeader), hdr - (uint32_t)sizeof(TcpHeader));
        c->snd_wnd = ntohs(t->window);                   /* (never scaled in a SYN) */
        c->cwnd = 10u * min32(c->snd_mss, TCP_MSS);      /* RFC 6928 */
        if (!c->retries) rtt_sample(c, (uint32_t)(timer_get_ms() - c->rtt_at));
        c->retries = 0;
        c->rto_at = c->expire = 0;
        c->state = TCP_STATE_ESTABLISHED;
        answer(c, TCP_FLAG_ACK);
        wake(c);
        return;
    }
    if (flags & TCP_FLAG_SYN) { answer(c, TCP_FLAG_ACK); return; }
    if (!(flags & TCP_FLAG_ACK)) return;

    take_ack(c, ack, (uint32_t)ntohs(t->window) << (c->wscale_ok ? c->snd_wscale : 0), !n && !(flags & TCP_FLAG_FIN));
    if (c->fin_acked) {
        if (c->tx_buf) kfree(c->tx_buf);
        c->tx_buf = NULL;
        c->tx_size = c->tx_head = 0;
        if (c->state == TCP_STATE_FIN_WAIT_1) {
            c->state = TCP_STATE_FIN_WAIT_2;
            c->expire = timer_get_ms() + TCP_FIN_WAIT_MS;
        } else if (c->state == TCP_STATE_CLOSING) {
            c->state = TCP_STATE_TIME_WAIT;
            c->expire = timer_get_ms() + TCP_TIME_WAIT_MS;
        } else if (c->state == TCP_STATE_LAST_ACK) { conn_over(c, 0); return; }
    }

    bool open = c->state == TCP_STATE_ESTABLISHED || c->state == TCP_STATE_FIN_WAIT_1 || c->state == TCP_STATE_FIN_WAIT_2;
    if (open && n && !c->refs) {                         /* data for a socket nobody holds */
        answer(c, TCP_FLAG_RST | TCP_FLAG_ACK);
        conn_over(c, 0);
        return;
    }
    if (open) {
        bool need_ack = take_data(c, seq, payload, n, (flags & TCP_FLAG_FIN) != 0);
        if (c->fin_received) {
            if (c->state == TCP_STATE_ESTABLISHED) c->state = TCP_STATE_CLOSE_WAIT;
            else if (c->state == TCP_STATE_FIN_WAIT_1) c->state = TCP_STATE_CLOSING;
            else { c->state = TCP_STATE_TIME_WAIT; c->expire = timer_get_ms() + TCP_TIME_WAIT_MS; }
        }
        /* Plain data in order: one ACK for a batch of segments -- every
           8th, and at the end of what this poll found (tcp_poll_done),
           within a millisecond. One for each was as many packets sent
           as received. Anything else (a gap: the peer counts repeated
           ACKs; a FIN; a full ring) is answered at once. */
        if (need_ack && n && c->rcv_nxt == seq + n && !c->ooo_n && !c->fin_received &&
            rx_window(c) >= 2 * TCP_MSS && c->ack_due < 7) c->ack_due++;
        else if (need_ack) answer(c, TCP_FLAG_ACK);
        else if (!n && SEQ_LT(seq, c->rcv_nxt)) answer(c, TCP_FLAG_ACK);   /* a keep-alive or window probe */
    } else if (n || (flags & TCP_FLAG_FIN) || SEQ_LT(seq, c->rcv_nxt)) answer(c, TCP_FLAG_ACK);       /* (its FIN again: our ACK was lost) */
    wake(c);
}

void tcp_handle_packet(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t *data, uint32_t len)
{
    /* the checksum (over the pseudo-header, the header and the data: 0 when
       whole) -- it was never checked, so a frame damaged on the way in (the
       NIC's / Wi-Fi driver's buffers under load) went into the stream as it
       was, and TLS above it failed (Chromium's ERR_SSL_PROTOCOL_ERROR on
       DuckDuckGo's parallel downloads). A damaged one is dropped: the peer
       sends it again. */
    if (tcp_checksum(src_ip, dst_ip, data, len) != 0) {
        static uint32_t bad;
        bad++;
        if ((bad & (bad - 1)) == 0) {                    /* 1, 2, 4, 8...: not a flood */
            char d[12]; int i = sizeof d - 1; uint32_t v = bad;
            d[i] = 0;
            do { d[--i] = (char)('0' + v % 10); v /= 10; } while (v);
            serial_write_string("[TCP] bad checksum: segments dropped ");
            serial_write_string(d + i);
            serial_write_string("\n");
        }
        return;
    }
    uint8_t out[sizeof g_ack_buf];
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    g_ack_len = 0;
    handle_locked(src_ip, data, len);
    uint32_t n = g_ack_len, ip = g_ack_ip;
    if (n) memcpy(out, g_ack_buf, n);
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    if (n) net_send_ipv4_now(ip, IP_PROTO_TCP, out, n);
}

/* ============================================================
 * The connections as a list (netlink sock_diag: ss)
 * ============================================================ */

int tcp_inet_list(InetSockEnt *out, int max)
{
    static const uint8_t lstate[] = {
        [TCP_STATE_CLOSED] = LTCP_CLOSE,           [TCP_STATE_LISTEN] = LTCP_LISTEN,
        [TCP_STATE_SYN_SENT] = LTCP_SYN_SENT,      [TCP_STATE_SYN_RECEIVED] = LTCP_SYN_RECV,
        [TCP_STATE_ESTABLISHED] = LTCP_ESTABLISHED, [TCP_STATE_FIN_WAIT_1] = LTCP_FIN_WAIT1,
        [TCP_STATE_FIN_WAIT_2] = LTCP_FIN_WAIT2,   [TCP_STATE_CLOSING] = LTCP_CLOSING,
        [TCP_STATE_TIME_WAIT] = LTCP_TIME_WAIT,    [TCP_STATE_CLOSE_WAIT] = LTCP_CLOSE_WAIT,
        [TCP_STATE_LAST_ACK] = LTCP_LAST_ACK,
    };
    int n = 0;
    uint64_t fl = spin_lock_irqsave(&g_tcp_lock);
    for (uint32_t i = 0; i < g_top && n < max; i++) {
        TcpConnection *c = g_conns[i];
        if (!c || !c->in_use) continue;
        InetSockEnt *e = &out[n++];
        e->lip = c->local_ip;     e->lport = c->local_port;
        e->rip = c->remote_ip;    e->rport = c->remote_port;
        e->state = c->state <= TCP_STATE_LAST_ACK ? lstate[c->state] : LTCP_CLOSE;
        e->rq = c->rx_len;
        e->wq = c->tx_len;
        e->uid = 0;
    }
    spin_unlock_irqrestore(&g_tcp_lock, fl);
    return n;
}
