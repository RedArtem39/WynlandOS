/*
 * WynlandOS - TCP Protocol Header
 *
 * Phase 5.8: TCP — 3-way handshake, data transfer, flow control, graceful close
 */
#pragma once

#include <wynland/types.h>
#include <wynland/net.h>
#include <wynland/waitqueue.h>

/* ============================================================
 * TCP Constants
 * ============================================================ */

/* TCP Flags */
#define TCP_FLAG_FIN   0x01
#define TCP_FLAG_SYN   0x02
#define TCP_FLAG_RST   0x04
#define TCP_FLAG_PSH   0x08
#define TCP_FLAG_ACK   0x10
#define TCP_FLAG_URG   0x20

/* TCP States */
#define TCP_STATE_CLOSED       0
#define TCP_STATE_LISTEN       1
#define TCP_STATE_SYN_SENT     2
#define TCP_STATE_SYN_RECEIVED 3
#define TCP_STATE_ESTABLISHED  4
#define TCP_STATE_FIN_WAIT_1   5
#define TCP_STATE_FIN_WAIT_2   6
#define TCP_STATE_CLOSING      7
#define TCP_STATE_TIME_WAIT    8
#define TCP_STATE_CLOSE_WAIT   9
#define TCP_STATE_LAST_ACK     10

/* Limits */
/* Connections are allocated as they are needed (32 fixed ones ran out with
   one browser). The table of pointers to them is the only fixed size: as
   many as there are ports to give out. */
#define TCP_MAX_CONNECTIONS    16384
/* The receive ring's free space is the window we advertise. It doubles as
   a download goes on: a peer sends one window a round trip, and 256 KB at
   60 ms was 4 MB/s, whatever the line. */
#define TCP_RX_BUF_SIZE        65536     /* a connection's ring at first */
#define TCP_RX_BUF_MAX         (4u << 20)
#define TCP_TX_BUF_SIZE        65536     /* what send() took and the peer has not acknowledged */
#define TCP_TX_BUF_MAX         (1u << 20)
#define TCP_RCV_WSCALE         7         /* our window in units of 128 bytes (a 4 MB one fits 16 bits) */
#define TCP_OOO_MAX            16        /* out-of-order ranges kept (the newest 4 SACKed) */
#define TCP_MSS                1460      /* Max Segment Size (ETH_MTU - IP_HDR - TCP_HDR) */
#define TCP_SYN_RETRIES        5         /* sent again after 1, 2, 4, 8 and 16 s; given up at 63 s */
#define TCP_RETRIES            10        /* the same bytes sent again so often: the peer is gone */
#define TCP_ORPHAN_RETRIES     6         /* ... when nobody holds the socket any more */
#define TCP_RTO_MIN_MS         200
#define TCP_RTO_MAX_MS         30000
#define TCP_FIN_WAIT_MS        60000     /* closed here, the peer's FIN does not come */
#define TCP_TIME_WAIT_MS       10000
#define TCP_EPHEMERAL_BASE     49152     /* Ephemeral port range start */

/* ============================================================
 * TCP Header
 * ============================================================ */

typedef struct {
    uint16_t src_port;       /* Network byte order */
    uint16_t dst_port;       /* Network byte order */
    uint32_t seq_num;        /* Network byte order */
    uint32_t ack_num;        /* Network byte order */
    uint8_t  data_offset;    /* Upper 4 bits: header length in 32-bit words */
    uint8_t  flags;          /* TCP flags (FIN, SYN, RST, PSH, ACK, URG) */
    uint16_t window;         /* Network byte order */
    uint16_t checksum;       /* Network byte order */
    uint16_t urgent_ptr;     /* Network byte order */
} __attribute__((packed)) TcpHeader;

/* ============================================================
 * TCP Connection (Transmission Control Block)
 * ============================================================ */

typedef struct TcpConnection {
    /* Connection identification (4-tuple) */
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;

    uint32_t idx;            /* its place in the table (VfsFile.current_cluster) */
    uint32_t refs;           /* open files on it; 0: an orphan, the kernel ends it alone */
    uint32_t users;          /* system calls inside it: its place is not given away */
    uint8_t  state;
    bool     in_use;
    bool     told;           /* connect() has said that it is connected */
    int      err;            /* errno for the next caller (SO_ERROR) */

    /* Send sequence variables */
    uint32_t snd_una;        /* Oldest unacknowledged sequence number */
    uint32_t snd_nxt;        /* Next sequence number to send */
    uint32_t snd_max;        /* the highest sequence number sent (an ACK up to it is good) */
    uint32_t snd_iss;        /* Initial send sequence number */
    uint32_t snd_wnd;        /* the peer's window, in bytes */
    uint16_t snd_mss;        /* the peer's MSS (536 when it says none) */
    uint8_t  snd_wscale;     /* the peer's window shift */
    bool     wscale_ok;      /* both sides scale their windows */
    bool     sack_ok;        /* the peer takes SACK blocks */

    /* Send ring: tx_len bytes from tx_head, the first is number snd_una */
    uint8_t *tx_buf;
    uint32_t tx_size, tx_head, tx_len;
    bool     tx_fin;         /* a FIN follows them */
    bool     fin_acked;
    bool     nospace;        /* a send() found no room */
    bool     edge;           /* ... and there is room again (EPOLLET) */
    bool     out_due;        /* something may be sent: the next tick looks */
    bool     rexmit;         /* the segment at snd_una once more */

    /* Congestion control (NewReno) and the retransmission timer (RFC 6298) */
    uint32_t cwnd, ssthresh, recover;
    bool     recovering;
    uint8_t  dupacks;
    uint8_t  retries;
    bool     syn_sent;       /* the SYN left (the gateway's address was known) */
    bool     rtt_on;
    uint32_t rtt_seq;
    uint64_t rtt_at;
    uint32_t srtt, rttvar;   /* ms, times 8 and times 4 */
    uint32_t rto;            /* ms */
    uint64_t rto_at;         /* timer_get_ms(); 0: off */
    uint64_t expire;         /* FIN_WAIT_2 of an orphan, TIME_WAIT, the SYN's start */

    /* Receive sequence variables */
    uint32_t rcv_nxt;        /* Next expected sequence number */

    /* Receive ring: rx_len bytes in order from rx_head, then -- at their
       places relative to rcv_nxt -- what came past a gap, its ranges in ooo_* */
    uint8_t *rx_buf;
    uint32_t rx_size;
    uint32_t rx_since;       /* bytes the reader took since it last grew */
    uint32_t rx_head;
    uint32_t rx_len;         /* Bytes available, in order */
    uint32_t ooo_s[TCP_OOO_MAX], ooo_e[TCP_OOO_MAX];   /* [start, end) sequence numbers */
    uint8_t  ooo_n;
    bool     rd_shut;        /* shutdown(SHUT_RD) */
    bool     fin_received;
    bool     fin_pending;    /* the peer's FIN came past a gap: taken at fin_seq */
    uint32_t fin_seq;
    uint8_t  ack_due;        /* segments taken and not acknowledged yet (tcp_poll_done) */
    uint32_t adv_wnd;        /* the window last advertised (bytes) */
    bool     wnd_small;      /* advertised less than an MSS: tell the peer when it opens */

    WaitQueue wq;            /* anything above changed. Its memory is never freed or cleared: poll() may sleep on it */
} TcpConnection;

/* ============================================================
 * TCP Public API. Everything here returns at once -- the handshake, the
 * retransmissions and the closing run from the timer tick -- except where
 * the caller asks to wait. Errors are negative errno values.
 * ============================================================ */

void tcp_init(void);

/* a new connection, its SYN on the way: its index, with one reference */
int  tcp_open(uint32_t remote_ip, uint16_t remote_port);
/* connect() on it once more: 0 connected, -EINPROGRESS, -EISCONN, the error
   it ended with; with wait, once it is one or the other */
int  tcp_connect_result(int idx, bool wait);
void tcp_ref(int idx);
void tcp_unref(int idx);     /* the last one closes it */

int64_t tcp_sock_send(int idx, const void *buf, uint64_t len, bool nonblock);
int64_t tcp_sock_recv(int idx, void *buf, uint64_t len, bool nonblock, bool peek);
int  tcp_sock_shutdown(int idx, int how);                 /* 0 read, 1 write, 2 both */
int  tcp_sock_error(int idx);                             /* SO_ERROR: the error, taken */
uint32_t tcp_sock_avail(int idx);                         /* FIONREAD */
/* poll()'s events (POLLIN, POLLOUT, POLLERR, POLLHUP, POLLRDHUP) and the queue to sleep on */
uint32_t tcp_sock_poll(int idx, WaitQueue **wq);
bool tcp_sock_edge(int idx);                              /* room came back since a send() found none (said once) */
/* the addresses (ip in network order); false for the peer's while not connected */
bool tcp_sock_name(int idx, bool peer, uint32_t *ip, uint16_t *port);

/* For the kernel's own HTTP and TLS clients: these wait. */
TcpConnection *tcp_connect(uint32_t remote_ip, uint16_t remote_port);
int  tcp_send(TcpConnection *conn, const void *data, uint32_t len);
int  tcp_recv(TcpConnection *conn, void *buf, uint32_t max_len);
void tcp_close(TcpConnection *conn);

/* ============================================================
 * Internal: called from net.c's net_poll()
 * ============================================================ */

void tcp_handle_packet(uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t *data, uint32_t len);
/* The batch of packets a poll of the card found is through (any: there were
   some): the ACKs due, what may be sent now, the timers */
void tcp_poll_done(bool any);
