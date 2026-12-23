/*
 * WynlandOS - Network Protocol Stack
 *
 * Phase 5: Full network stack — Ethernet, ARP, IPv4, ICMP, UDP, DHCP, DNS
 *
 * Implements: net_init, net_poll, net_process_packet, net_dhcp_request,
 *             net_ping, net_dns_resolve, net_send_udp, net_arp_resolve,
 *             and all configuration getters.
 */

#include <wynland/sched.h>
#include <wynland/random.h>
#include <wynland/net.h>
#include <wynland/virtio.h>
#include <wynland/types.h>
#include <wynland/tcp.h>
#include <wynland/udpsock.h>
#include <wynland/spinlock.h>

/* ============================================================
 * External helpers (provided by the kernel elsewhere)
 * ============================================================ */

extern void serial_write_string(const char *s);
extern void uint_to_str(uint32_t val, char *buf);
extern void uint_to_hex(uint32_t val, char *buf);

/* ============================================================
 * Static state
 * ============================================================ */

static uint8_t  our_mac[ETH_ALEN];
static uint32_t our_ip;
static uint32_t our_netmask;
static uint32_t our_gateway;
static uint32_t our_dns;

static ArpEntry arp_cache[ARP_CACHE_SIZE];

static bool     network_up;
static volatile bool ping_reply_received;
static volatile bool dhcp_offer_received;
static volatile bool dhcp_ack_received;
static volatile bool dns_reply_received;
static uint32_t dns_resolved_ip;
/* the query in flight: random id and source port, as RFC 5452 asks -- a
   fixed id (0xABCD) from a fixed port (12345) let anyone on the network
   answer first with any address */
static volatile bool dns_waiting;
static uint16_t dns_query_id;
static uint16_t dns_query_port;

static uint16_t ip_id_counter;


static uint32_t dhcp_offered_ip;
static uint32_t dhcp_server_id;
static uint32_t g_lease_s;                  /* the lease, s */

/* ============================================================
 * Forward declarations of internal handlers
 * ============================================================ */

static void handle_arp(const uint8_t *data, uint32_t len);
static void arp_forget(void);
static void handle_ipv4(const uint8_t *data, uint32_t len, const uint8_t *eth_frame);
static void handle_icmp(const uint8_t *data, uint32_t len, const Ipv4Header *ip_hdr);
static void handle_udp(const uint8_t *data, uint32_t len, const Ipv4Header *ip_hdr);
static void handle_dhcp(const uint8_t *data, uint32_t len);
static void handle_dns_response(const uint8_t *data, uint32_t len);

uint16_t ip_checksum(const void *data, uint32_t len);
static bool net_send_raw_eth(const uint8_t *dst_mac, const uint8_t *src_mac,
                             uint16_t type, const void *payload, uint32_t payload_len);
bool net_send_ipv4(uint32_t dst_ip, uint8_t protocol,
                   const void *payload, uint32_t len);

/* ============================================================
 * IP checksum — standard ones-complement sum
 * ============================================================ */

uint16_t ip_checksum(const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sum = 0;
    uint32_t i;

    for (i = 0; i + 1 < len; i += 2) {
        uint16_t word = (uint16_t)((uint16_t)p[i] << 8 | p[i + 1]);
        sum += word;
    }
    if (len & 1) {
        sum += (uint16_t)p[len - 1] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

/* ============================================================
 * Initialization / poll
 * ============================================================ */

static uint64_t net_tsc_per_ms;
uint64_t net_tsc_ms(void) { return net_tsc_per_ms; }   /* TSC ticks per ms (0 before calibration) */

static inline uint64_t net_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* TSC ticks per ms, measured against the 1 kHz PIT over ~20 ms. Needs
   interrupts on (boot-time net_init()); otherwise, or if the clock does not
   move, assume a 3 GHz TSC -- only the length of a timeout depends on it. */
static void net_calibrate_tsc(void)
{
    extern uint64_t timer_get_ms(void);
    uint64_t rf;
    __asm__ volatile("pushfq; pop %0" : "=r"(rf));
    net_tsc_per_ms = 3000000;
    if (!(rf & 0x200)) return;
    uint64_t m0 = timer_get_ms(), guard = 0;
    while (timer_get_ms() == m0 && ++guard < 500000000ull) { }
    uint64_t t0 = net_rdtsc(), m1 = timer_get_ms();
    while (timer_get_ms() < m1 + 20 && ++guard < 2000000000ull) { }
    uint64_t dt = net_rdtsc() - t0, dm = timer_get_ms() - m1;
    if (dm >= 20 && dt / dm >= 100000) net_tsc_per_ms = dt / dm;
}

/* Deadlines are in ns of the kernel's clock, not in this core's TSC: the
   cores' may differ (196 ms on a laptop), and a wait may end on another. */
extern uint64_t sched_clock_ns(void);
uint64_t net_deadline_ms(uint32_t ms)
{
    if (!net_tsc_per_ms) net_calibrate_tsc();
    return sched_clock_ns() + (uint64_t)ms * 1000000ULL;
}

bool net_past(uint64_t deadline)
{
    return (int64_t)(sched_clock_ns() - deadline) >= 0;
}

/* The NIC: virtio-net (a VM), else a USB one (a phone's tethering,
   drivers/usb/usb_net.c) -- which may come and go. */
static bool g_virtio_nic;
extern bool usb_net_ready(void);
extern bool usb_net_send(const void *data, uint32_t len);
extern int  usb_net_receive(void *buf, uint32_t max);
extern void usb_net_get_mac(uint8_t *mac);

/* ... or an RTL8125B with a cable in it (drivers/net/rge.c) */
extern bool rge_net_ready(void);
extern bool rge_net_send(const void *data, uint32_t len);
extern int  rge_net_receive(void *buf, uint32_t max);
extern void rge_net_get_mac(uint8_t *mac);

/* ... or the Wi-Fi card (drivers/net/iwx.c): once it has the keys of an access point */
extern bool iwx_net_ready(void);
extern bool iwx_net_send(const void *data, uint32_t len);
extern int  iwx_net_receive(void *buf, uint32_t max);
extern void iwx_net_get_mac(uint8_t *mac);

/* boot.cfg "netloss=N": every Nth frame, each way, is lost (tests/nettest.c
   on a bad link) */
static uint32_t g_loss;
void net_set_loss(uint32_t n) { g_loss = n; }
static bool lost(void)
{
    static uint32_t k;
    return g_loss && __atomic_add_fetch(&k, 1, __ATOMIC_RELAXED) % g_loss == 0;
}

static bool nic_send(const void *data, uint32_t len)
{
    if (lost()) return true;
    if (g_virtio_nic) return virtio_net_send(data, len);
    if (rge_net_ready()) return rge_net_send(data, len);
    if (usb_net_ready()) return usb_net_send(data, len);
    return iwx_net_send(data, len);
}

static int nic_receive(void *buf, uint32_t max)
{
    if (g_virtio_nic) return virtio_net_receive(buf, max);
    if (rge_net_ready()) return rge_net_receive(buf, max);
    if (usb_net_ready()) return usb_net_receive(buf, max);
    return iwx_net_receive(buf, max);
}

/* a NIC is there; a cable's, USB or Wi-Fi one's address becomes ours */
bool net_nic_present(void)
{
    if (g_virtio_nic) return true;
    if (rge_net_ready()) { rge_net_get_mac(our_mac); return true; }
    if (usb_net_ready()) { usb_net_get_mac(our_mac); return true; }
    if (iwx_net_ready()) { iwx_net_get_mac(our_mac); return true; }
    return false;
}

/* which card is the NIC (netlink names it: eth0, or wlan0 for Wi-Fi) */
int net_nic_kind(void)
{
    if (g_virtio_nic) return 1;
    if (rge_net_ready()) return 4;
    if (usb_net_ready()) return 2;
    if (iwx_net_ready()) return 3;
    return 0;
}

/* the NIC went away: no address, no routes, nothing cached */
void net_link_down(void)
{
    network_up = false;
    our_ip = our_netmask = our_gateway = our_dns = 0;
    g_lease_s = 0;
    arp_forget();
}

bool net_init(void)
{
    net_calibrate_tsc();
    g_virtio_nic = virtio_net_init();
    virtio_net_get_mac(our_mac);

    our_ip      = 0;
    our_netmask = 0;
    our_gateway = 0;
    our_dns     = 0;
    network_up  = false;
    ip_id_counter = 0;

    memset(arp_cache, 0, sizeof(arp_cache));

    serial_write_string("[NET] Network stack initialised\n");
    return true;
}

static volatile int in_poll;   /* inside net_poll(): packet handlers run */

/* One step of a bounded network wait (ARP, DHCP, ping, DNS, TCP connect
   and close). From a thread -- a syscall, a kernel thread -- it sleeps a
   millisecond with interrupts on: the timer tick keeps polling the NIC,
   and sound, other threads and the clock run on. These loops used to spin
   with interrupts off for up to 5 s, freezing the whole system (audio
   replayed stale buffers meanwhile). Inside packet processing (an ARP
   lookup for an ACK sent from the timer interrupt) it must not sleep and
   just spins, as before. */
void net_wait_tick(void)
{
    extern Thread *sched_current(void);
    if (in_poll || !sched_current()) {
        __asm__ volatile("pause");
        return;
    }
    sched_sleep_ms(1);
}

void net_poll(void)
{
    static uint8_t rx_buf[NET_PKT_BUF];
    int received;

    /* The timer IRQ polls too: with the network brought up by a kernel
       thread running with interrupts on, an IRQ could land inside this
       loop and run it again over the same buffer. A second caller skips. */
    if (__sync_lock_test_and_set(&in_poll, 1)) return;
    /* half a millisecond of it at most, and the rest on the next tick: a
       fast download kept the timer interrupt in here for 30 ms and more */
    uint64_t end = sched_clock_ns() + 500000;
    bool any = false;
    while (!net_past(end)) {
        received = nic_receive(rx_buf, sizeof(rx_buf));
        if (received <= 0)
            break;
        any = true;
        if (!lost()) net_process_packet(rx_buf, (uint32_t)received);
    }
    tcp_poll_done(any);
    __sync_lock_release(&in_poll);
}

/* ============================================================
 * Getters
 * ============================================================ */

uint32_t net_get_ip(void)      { return our_ip; }
uint32_t net_get_gateway(void) { return our_gateway; }
uint32_t net_get_netmask(void) { return our_netmask; }
uint32_t net_get_dns(void)     { return our_dns; }

void net_get_mac(uint8_t *mac)
{
    memcpy(mac, our_mac, ETH_ALEN);
}

bool net_is_up(void)
{
    return network_up;
}

/* ============================================================
 * Packet dispatch
 * ============================================================ */

void net_process_packet(const void *data, uint32_t len)
{
    const EthHeader *eth;

    if (len < sizeof(EthHeader))
        return;

    eth = (const EthHeader *)data;

    switch (ntohs(eth->type)) {
    case ETH_TYPE_ARP:
        handle_arp((const uint8_t *)data + ETH_HLEN, len - ETH_HLEN);
        break;
    case ETH_TYPE_IPV4:
        handle_ipv4((const uint8_t *)data + ETH_HLEN, len - ETH_HLEN,
                    (const uint8_t *)data);
        break;
    default:
        break;
    }
}

/* ============================================================
 * ARP handling
 * ============================================================ */

/* ---- ARP's memory: the addresses known, those asked for, and the frames
   that wait for an answer (g_arp_lock; the timer's side and any thread) */
static Spinlock g_arp_lock = SPINLOCK_INIT("arp");
static uint32_t g_arp_next;                 /* the entry given up next, when all are taken */

#define ARP_ASKED 32
static struct { uint32_t ip; uint64_t until; } g_arp_asked[ARP_ASKED];
static uint32_t g_arp_asked_next;

#define ARP_WAIT 32
static struct { uint32_t ip; uint32_t len; uint64_t until; uint8_t frame[1514]; } g_arp_wait[ARP_WAIT];

static bool arp_lookup(uint32_t ip, uint8_t *mac, bool *old)
{
    bool ok = false;
    uint64_t fl = spin_lock_irqsave(&g_arp_lock);
    for (uint32_t i = 0; i < ARP_CACHE_SIZE && !ok; i++)
        if (arp_cache[i].valid && arp_cache[i].ip == ip) {
            memcpy(mac, arp_cache[i].mac, ETH_ALEN);
            if (old) *old = net_past(arp_cache[i].fresh);
            ok = true;
        }
    spin_unlock_irqrestore(&g_arp_lock, fl);
    return ok;
}

static void arp_store(uint32_t ip, const uint8_t *mac)
{
    uint64_t fl = spin_lock_irqsave(&g_arp_lock);
    uint32_t at = ARP_CACHE_SIZE;
    for (uint32_t i = 0; i < ARP_CACHE_SIZE; i++)
        if (arp_cache[i].valid && arp_cache[i].ip == ip) at = i;
    for (uint32_t i = 0; i < ARP_CACHE_SIZE && at == ARP_CACHE_SIZE; i++)
        if (!arp_cache[i].valid) at = i;
    while (at == ARP_CACHE_SIZE) {          /* all taken: the next one, never the gateway's */
        uint32_t i = g_arp_next++ % ARP_CACHE_SIZE;
        if (arp_cache[i].ip != our_gateway) at = i;
    }
    arp_cache[at].ip = ip;
    memcpy(arp_cache[at].mac, mac, ETH_ALEN);
    arp_cache[at].fresh = net_deadline_ms(60000);   /* then asked again, and used meanwhile */
    arp_cache[at].valid = true;
    spin_unlock_irqrestore(&g_arp_lock, fl);
}

/* is ip to be asked for now? (once in 500 ms at most) */
static bool arp_may_ask(uint32_t ip)
{
    bool ask = true;
    uint64_t fl = spin_lock_irqsave(&g_arp_lock);
    for (uint32_t i = 0; i < ARP_ASKED; i++)
        if (g_arp_asked[i].ip == ip && !net_past(g_arp_asked[i].until)) ask = false;
    if (ask) {
        uint32_t i = g_arp_asked_next++ % ARP_ASKED;
        g_arp_asked[i].ip = ip;
        g_arp_asked[i].until = net_deadline_ms(500);
    }
    spin_unlock_irqrestore(&g_arp_lock, fl);
    return ask;
}
static bool arp_answered(uint32_t ip)
{
    bool asked = false;
    uint64_t fl = spin_lock_irqsave(&g_arp_lock);
    for (uint32_t i = 0; i < ARP_ASKED; i++)
        if (ip && g_arp_asked[i].ip == ip) {
            if (!net_past(g_arp_asked[i].until + 2500000000ull)) asked = true;   /* (3 s to answer) */
            g_arp_asked[i].ip = 0;
        }
    spin_unlock_irqrestore(&g_arp_lock, fl);
    return asked;
}

/* a frame whose receiver is being asked for (the oldest gives way) */
static void arp_hold(uint32_t ip, const uint8_t *frame, uint32_t len)
{
    if (len > sizeof g_arp_wait[0].frame) return;
    uint64_t fl = spin_lock_irqsave(&g_arp_lock);
    uint32_t at = 0;
    for (uint32_t i = 0; i < ARP_WAIT; i++) {
        if (!g_arp_wait[i].len || net_past(g_arp_wait[i].until)) { at = i; break; }
        if ((int64_t)(g_arp_wait[i].until - g_arp_wait[at].until) < 0) at = i;
    }
    g_arp_wait[at].ip = ip;
    g_arp_wait[at].len = len;
    g_arp_wait[at].until = net_deadline_ms(3000);
    memcpy(g_arp_wait[at].frame, frame, len);
    spin_unlock_irqrestore(&g_arp_lock, fl);
}
static void arp_flush(uint32_t ip, const uint8_t *mac)
{
    uint8_t f[1514];
    for (uint32_t i = 0; i < ARP_WAIT; i++) {
        uint32_t len = 0;
        uint64_t fl = spin_lock_irqsave(&g_arp_lock);
        if (g_arp_wait[i].len && g_arp_wait[i].ip == ip) {
            if (!net_past(g_arp_wait[i].until)) { len = g_arp_wait[i].len; memcpy(f, g_arp_wait[i].frame, len); }
            g_arp_wait[i].len = 0;
        }
        spin_unlock_irqrestore(&g_arp_lock, fl);
        if (!len) continue;
        memcpy(f, mac, ETH_ALEN);
        nic_send(f, len);
    }
}
static void arp_forget(void)
{
    uint64_t fl = spin_lock_irqsave(&g_arp_lock);
    memset(arp_cache, 0, sizeof(arp_cache));
    memset(g_arp_asked, 0, sizeof g_arp_asked);
    for (uint32_t i = 0; i < ARP_WAIT; i++) g_arp_wait[i].len = 0;
    spin_unlock_irqrestore(&g_arp_lock, fl);
}

static void handle_arp(const uint8_t *data, uint32_t len)
{
    const ArpHeader *arp;

    if (len < sizeof(ArpHeader))
        return;

    arp = (const ArpHeader *)data;

    if (ntohs(arp->opcode) == ARP_OP_REQUEST && arp->target_ip == our_ip) {
        /* Build ARP reply */
        uint8_t frame[ETH_HLEN + sizeof(ArpHeader)];
        EthHeader *eth_reply = (EthHeader *)frame;
        ArpHeader *arp_reply = (ArpHeader *)(frame + ETH_HLEN);

        memcpy(eth_reply->dst, arp->sender_mac, ETH_ALEN);
        memcpy(eth_reply->src, our_mac, ETH_ALEN);
        eth_reply->type = htons(ETH_TYPE_ARP);

        arp_reply->hw_type    = htons(1);
        arp_reply->proto_type = htons(ETH_TYPE_IPV4);
        arp_reply->hw_len     = ETH_ALEN;
        arp_reply->proto_len  = 4;
        arp_reply->opcode     = htons(ARP_OP_REPLY);
        memcpy(arp_reply->sender_mac, our_mac, ETH_ALEN);
        arp_reply->sender_ip  = our_ip;
        memcpy(arp_reply->target_mac, arp->sender_mac, ETH_ALEN);
        arp_reply->target_ip  = arp->sender_ip;

        nic_send(frame, sizeof(frame));

    } else if (ntohs(arp->opcode) == ARP_OP_REPLY) {
        /* Only replies meant for us, from our own subnet, and new entries
           only for an address we asked about: every unsolicited reply used
           to be cached, so anyone on the LAN could claim the gateway's
           address and see (or change) all our traffic. */
        if (ntohs(arp->hw_type) != 1 || ntohs(arp->proto_type) != ETH_TYPE_IPV4 ||
            arp->hw_len != ETH_ALEN || arp->proto_len != 4)
            return;
        if (arp->target_ip != our_ip) return;
        if (our_netmask && (arp->sender_ip & our_netmask) != (our_ip & our_netmask)) return;
        bool asked = arp_answered(arp->sender_ip);
        if (!asked) return;            /* no news, and no silent changes to a cached address */
        arp_store(arp->sender_ip, arp->sender_mac);
        arp_flush(arp->sender_ip, arp->sender_mac);
    }
}

/* ============================================================
 * IPv4 handling
 * ============================================================ */

static void handle_ipv4(const uint8_t *data, uint32_t len,
                        const uint8_t *eth_frame)
{
    const Ipv4Header *ip_hdr;
    uint32_t ihl;
    uint32_t payload_len;
    const uint8_t *payload;

    (void)eth_frame;

    if (len < sizeof(Ipv4Header))
        return;

    ip_hdr = (const Ipv4Header *)data;

    /* Check IPv4 version */
    if ((ip_hdr->ver_ihl >> 4) != 4)
        return;

    ihl = (uint32_t)(ip_hdr->ver_ihl & 0x0F) * 4;
    if (ihl < 20 || ihl > len)
        return;
    /* the header's own checksum (0 over a whole one): never checked before */
    if (ip_checksum(data, ihl) != 0)
        return;

    /* Use the IP header's own total_length, not the raw Ethernet frame
       length -- small packets (bare ACKs, FINs) get zero-padded by the
       sender/NIC to Ethernet's 60-byte minimum frame size, and treating
       that padding as real IP payload silently corrupts every short
       segment's payload_len (and whatever protocol handler reads past
       the real packet boundary into the padding zeros). */
    {
        uint32_t ip_total_len = (uint32_t)ntohs(ip_hdr->total_length);
        if (ip_total_len < ihl)
            return; /* malformed */
        if (ip_total_len > len)
            ip_total_len = len; /* truncated capture safety clamp */
        payload     = data + ihl;
        payload_len = ip_total_len - ihl;
    }

    /* No reassembly here: a fragment (more-fragments bit or an offset)
       used to be handed on as if it were the whole TCP/UDP segment. */
    if (ntohs(ip_hdr->flags_frag) & 0x3FFF)
        return;

    /* Addressed to us. Broadcasts are fine for UDP (DHCP, before we even
       have an address); everything else must name our address. */
    bool to_us = our_ip && ip_hdr->dst_ip == our_ip;
    bool bcast = ip_hdr->dst_ip == 0xFFFFFFFFu ||
                 (our_netmask && ip_hdr->dst_ip == ((our_ip & our_netmask) | ~our_netmask));
    if (!to_us && !(ip_hdr->protocol == IP_PROTO_UDP && (bcast || !our_ip)))
        return;

    switch (ip_hdr->protocol) {
    case IP_PROTO_ICMP:
        handle_icmp(payload, payload_len, ip_hdr);   /* to_us only: no broadcast echo */
        break;
    case IP_PROTO_TCP:
        tcp_handle_packet(ip_hdr->src_ip, ip_hdr->dst_ip, payload, payload_len);
        break;
    case IP_PROTO_UDP:
        handle_udp(payload, payload_len, ip_hdr);
        break;
    default:
        break;
    }
}

/* ============================================================
 * ICMP handling
 * ============================================================ */

static bool net_send_ipv4_later(uint32_t dst_ip, uint8_t protocol, const void *payload, uint32_t len);
static void handle_icmp(const uint8_t *data, uint32_t len,
                        const Ipv4Header *ip_hdr)
{
    const IcmpHeader *icmp;

    if (len < sizeof(IcmpHeader))
        return;

    icmp = (const IcmpHeader *)data;

    if (icmp->type == ICMP_TYPE_ECHO_REQUEST && icmp->code == 0) {
        /* the timer runs this: a sender whose address is not known must not
           be waited for (a ping from anyone new stopped the machine for 1 s) */
        uint8_t reply[NET_PKT_BUF];
        if (len > 1480) return;
        memcpy(reply, data, len);
        IcmpHeader *icmp_r = (IcmpHeader *)reply;
        icmp_r->type     = ICMP_TYPE_ECHO_REPLY;
        icmp_r->code     = 0;
        icmp_r->checksum = 0;
        icmp_r->checksum = htons(ip_checksum(icmp_r, len));
        net_send_ipv4_later(ip_hdr->src_ip, IP_PROTO_ICMP, reply, len);

    } else if (icmp->type == ICMP_TYPE_ECHO_REPLY) {
        ping_reply_received = true;
    }
}

/* ============================================================
 * UDP handling
 * ============================================================ */

static void handle_udp(const uint8_t *data, uint32_t len,
                       const Ipv4Header *ip_hdr)
{
    const UdpHeader *udp;
    uint16_t dst_port;
    uint16_t src_port;
    uint32_t udp_payload_len;
    const uint8_t *udp_payload;

    if (len < sizeof(UdpHeader))
        return;

    udp = (const UdpHeader *)data;
    dst_port = ntohs(udp->dst_port);
    src_port = ntohs(udp->src_port);

    udp_payload     = data + sizeof(UdpHeader);
    udp_payload_len = len - sizeof(UdpHeader);

    if (dst_port == DHCP_CLIENT_PORT) {
        handle_dhcp(udp_payload, udp_payload_len);
    } else if (dns_waiting && src_port == 53 && dst_port == dns_query_port &&
               ip_hdr->src_ip == our_dns) {
        /* The OS's own dedicated Ring-0 DNS client (net_dns_resolve())
           always queries from this fixed local port -- kept as its own
           narrow check (not just "src_port == 53") so a real userspace
           resolver's own DNS query, sent from a completely different
           ephemeral port via udp_socket_*, doesn't get misrouted into
           this legacy singleton-state handler instead of its own socket. */
        handle_dns_response(udp_payload, udp_payload_len);
    } else {
        udp_socket_deliver(ip_hdr->src_ip, src_port, dst_port,
                           udp_payload, udp_payload_len);
    }
}

/* ============================================================
 * Raw Ethernet send
 * ============================================================ */

static bool net_send_raw_eth(const uint8_t *dst_mac, const uint8_t *src_mac,
                             uint16_t type, const void *payload,
                             uint32_t payload_len)
{
    /* on the stack: one shared buffer had the timer's net_poll() build an
       ACK over a frame another core (or this one, interrupted) was sending */
    uint8_t tx_buf[NET_PKT_BUF];
    EthHeader *eth;
    uint32_t frame_len = ETH_HLEN + payload_len;

    if (payload_len > NET_PKT_BUF || frame_len > sizeof(tx_buf))
        return false;

    eth = (EthHeader *)tx_buf;
    memcpy(eth->dst, dst_mac, ETH_ALEN);
    memcpy(eth->src, src_mac, ETH_ALEN);
    eth->type = htons(type);
    memcpy(tx_buf + ETH_HLEN, payload, payload_len);

    return nic_send(tx_buf, frame_len);
}

/* ============================================================
 * IPv4 send helper
 * ============================================================ */

static bool arp_known(uint32_t ip, uint8_t *out_mac);
static uint32_t next_hop(uint32_t ip);

static bool send_ipv4(uint32_t dst_ip, uint8_t protocol, const void *payload, uint32_t len, int wait)
{
    uint8_t ip_pkt[sizeof(Ipv4Header) + NET_PKT_BUF];
    Ipv4Header *ip_hdr;
    uint32_t total_len = sizeof(Ipv4Header) + len;
    uint8_t dst_mac[ETH_ALEN];

    if (len > NET_PKT_BUF)
        return false;

    /* Resolve destination MAC */
    bool known = wait == 1 ? net_arp_resolve(dst_ip, dst_mac) : arp_known(dst_ip, dst_mac);
    if (!known && wait != 2)
        return false;

    ip_hdr = (Ipv4Header *)ip_pkt;
    ip_hdr->ver_ihl      = 0x45;
    ip_hdr->tos           = 0;
    ip_hdr->total_length  = htons((uint16_t)total_len);
    ip_hdr->id            = htons(__atomic_fetch_add(&ip_id_counter, 1, __ATOMIC_RELAXED));
    ip_hdr->flags_frag    = 0;
    ip_hdr->ttl           = 64;
    ip_hdr->protocol      = protocol;
    ip_hdr->checksum      = 0;
    ip_hdr->src_ip        = our_ip;
    ip_hdr->dst_ip        = dst_ip;
    ip_hdr->checksum      = htons(ip_checksum(ip_hdr, sizeof(Ipv4Header)));

    memcpy(ip_pkt + sizeof(Ipv4Header), payload, len);

    if (!known) {                               /* it goes out with the answer (arp_flush) */
        uint8_t f[1514];
        if (ETH_HLEN + total_len > sizeof f) return false;
        memset(f, 0, ETH_ALEN);
        memcpy(f + ETH_ALEN, our_mac, ETH_ALEN);
        f[12] = 0x08; f[13] = 0x00;
        memcpy(f + ETH_HLEN, ip_pkt, total_len);
        arp_hold(next_hop(dst_ip), f, ETH_HLEN + total_len);
        return true;
    }
    return net_send_raw_eth(dst_mac, our_mac, ETH_TYPE_IPV4, ip_pkt, total_len);
}

/* waits for the address of the host (or the gateway) if it must: a thread's */
bool net_send_ipv4(uint32_t dst_ip, uint8_t protocol, const void *payload, uint32_t len)
{
    return send_ipv4(dst_ip, protocol, payload, len, 1);
}
/* never waits: false when the address is not known yet (it is asked for) or
   the card is full. TCP's, whose timer sends again. */
bool net_send_ipv4_now(uint32_t dst_ip, uint8_t protocol, const void *payload, uint32_t len)
{
    return send_ipv4(dst_ip, protocol, payload, len, 0);
}

/* never waits: with the address not known yet the packet is kept until it is */
static bool net_send_ipv4_later(uint32_t dst_ip, uint8_t protocol, const void *payload, uint32_t len)
{
    return send_ipv4(dst_ip, protocol, payload, len, 2);
}

/* ============================================================
 * UDP send
 * ============================================================ */

bool net_send_udp(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                  const void *data, uint32_t len)
{
    uint8_t udp_pkt[sizeof(UdpHeader) + NET_PKT_BUF];
    UdpHeader *udp;
    uint32_t udp_total = sizeof(UdpHeader) + len;

    if (len > NET_PKT_BUF)
        return false;

    udp = (UdpHeader *)udp_pkt;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length   = htons((uint16_t)udp_total);
    udp->checksum = 0;  /* UDP checksum is optional in IPv4 */

    memcpy(udp_pkt + sizeof(UdpHeader), data, len);

    return net_send_ipv4_later(dst_ip, IP_PROTO_UDP, udp_pkt, udp_total);
}

/* ============================================================
 * ARP resolution
 * ============================================================ */

/* the MAC for ip (the gateway's, for another subnet) when it is known;
   else it is asked for */
static uint32_t next_hop(uint32_t ip)
{
    return (ip & our_netmask) != (our_ip & our_netmask) ? our_gateway : ip;
}
static bool ip_is_bcast(uint32_t ip)
{
    return ip == 0xFFFFFFFFu || (our_netmask && ip == ((our_ip & our_netmask) | ~our_netmask));
}

static bool arp_known(uint32_t ip, uint8_t *out_mac)
{
    if (ip_is_bcast(ip)) { memset(out_mac, 0xFF, ETH_ALEN); return true; }
    if ((ip & 0xF0) == 0xE0) {                  /* multicast: the group's own MAC */
        const uint8_t *b = (const uint8_t *)&ip;
        out_mac[0] = 0x01; out_mac[1] = 0x00; out_mac[2] = 0x5E;
        out_mac[3] = b[1] & 0x7F; out_mac[4] = b[2]; out_mac[5] = b[3];
        return true;
    }
    uint32_t target_ip = next_hop(ip);
    bool old = false, known = arp_lookup(target_ip, out_mac, &old);
    if (known && !old) return true;
    if (!target_ip || !arp_may_ask(target_ip)) return known;

    uint8_t broadcast_mac[ETH_ALEN] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t arp_pkt[sizeof(ArpHeader)];
    ArpHeader *arp = (ArpHeader *)arp_pkt;
    arp->hw_type    = htons(1);
    arp->proto_type = htons(ETH_TYPE_IPV4);
    arp->hw_len     = ETH_ALEN;
    arp->proto_len  = 4;
    arp->opcode     = htons(ARP_OP_REQUEST);
    memcpy(arp->sender_mac, our_mac, ETH_ALEN);
    arp->sender_ip  = our_ip;
    memset(arp->target_mac, 0, ETH_ALEN);
    arp->target_ip  = target_ip;
    net_send_raw_eth(broadcast_mac, our_mac, ETH_TYPE_ARP,
                     arp_pkt, sizeof(ArpHeader));
    return known;
}

/* waits for the answer: a thread's, never the timer's */
bool net_arp_resolve(uint32_t ip, uint8_t *out_mac)
{
    if (arp_known(ip, out_mac)) return true;
    uint64_t arp_deadline = net_deadline_ms(1000);
    while (!net_past(arp_deadline)) {
        net_wait_tick();
        net_poll();
        if (arp_known(ip, out_mac)) return true;    /* (asks again after 500 ms) */
    }
    return false;
}

/* ============================================================
 * DHCP flow
 * ============================================================ */

/* The answer waited for: DHCP_OFFER, DHCP_ACK, or 0 -- then every DHCP
   packet is somebody else's. Broadcast answers to other machines used to
   be taken for ours, and their address, gateway and DNS became ours. */
static volatile uint8_t g_dhcp_want;
static volatile bool g_dhcp_nak;
static uint32_t g_dhcp_xid;

static bool same_mac(const uint8_t *a, const uint8_t *b)
{
    for (int i = 0; i < ETH_ALEN; i++) if (a[i] != b[i]) return false;
    return true;
}

static void handle_dhcp(const uint8_t *data, uint32_t len)
{
    if (len < sizeof(DhcpHeader)) return;
    const DhcpHeader *dhcp = (const DhcpHeader *)data;
    if (!g_dhcp_want || dhcp->op != 2 || dhcp->xid != g_dhcp_xid ||
        !same_mac(dhcp->chaddr, our_mac))
        return;

    const uint8_t *opts = data + sizeof(DhcpHeader);
    uint32_t opts_len = len - sizeof(DhcpHeader), offset = 0;
    uint8_t type = 0;
    uint32_t mask = 0, gw = 0, dns = 0, server = 0, lease = 0;
    while (offset < opts_len) {
        uint8_t code = opts[offset];
        if (code == DHCP_OPT_END) break;
        if (code == 0) { offset++; continue; }              /* pad */
        if (offset + 1 >= opts_len) break;
        uint8_t n = opts[offset + 1];
        const uint8_t *v = &opts[offset + 2];
        if (offset + 2 + n > opts_len) break;
        if (code == DHCP_OPT_MSGTYPE && n >= 1) type = v[0];
        else if (code == DHCP_OPT_SUBNET && n >= 4) memcpy(&mask, v, 4);
        else if (code == DHCP_OPT_ROUTER && n >= 4) memcpy(&gw, v, 4);
        else if (code == DHCP_OPT_DNS && n >= 4) memcpy(&dns, v, 4);
        else if (code == DHCP_OPT_SERVERID && n >= 4) memcpy(&server, v, 4);
        else if (code == 51 && n >= 4)                      /* the lease's time, s */
            lease = (uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3];
        offset += 2 + n;
    }

    if (type == DHCP_OFFER && g_dhcp_want == DHCP_OFFER && dhcp->yiaddr) {
        dhcp_offered_ip = dhcp->yiaddr;
        dhcp_server_id = server;
        g_dhcp_want = 0;
        dhcp_offer_received = true;
        serial_write_string("[DHCP] Offer received\n");
    } else if (type == DHCP_ACK && g_dhcp_want == DHCP_ACK && dhcp->yiaddr) {
        if (dhcp->yiaddr != our_ip) { extern void tcp_addr_changed(uint32_t ip); tcp_addr_changed(dhcp->yiaddr); }
        our_ip = dhcp->yiaddr;
        our_netmask = mask;
        our_gateway = gw;
        our_dns = dns ? dns : gw;
        g_lease_s = lease ? lease : 0xFFFFFFFFu;
        g_dhcp_want = 0;
        network_up = true;
        dhcp_ack_received = true;
        serial_write_string("[DHCP] ACK received — network up\n");
    } else if (type == 6 && g_dhcp_want == DHCP_ACK) {      /* NAK */
        g_dhcp_want = 0;
        g_dhcp_nak = true;
        serial_write_string("[DHCP] the server refused the address\n");
    }
}

/* one message out, by hand: there may be no address yet. from: 0, or our
   address (a renewal: ciaddr says it, no other option) */
static void dhcp_send(uint8_t type, uint32_t from)
{
    uint8_t frame[ETH_HLEN + sizeof(Ipv4Header) + sizeof(UdpHeader) + sizeof(DhcpHeader) + 64];
    memset(frame, 0, sizeof(frame));

    EthHeader *eth = (EthHeader *)frame;
    memset(eth->dst, 0xFF, ETH_ALEN);
    memcpy(eth->src, our_mac, ETH_ALEN);
    eth->type = htons(ETH_TYPE_IPV4);

    DhcpHeader *dhcp = (DhcpHeader *)(frame + ETH_HLEN + sizeof(Ipv4Header) + sizeof(UdpHeader));
    dhcp->op           = 1;                 /* BOOTREQUEST */
    dhcp->htype        = 1;                 /* Ethernet */
    dhcp->hlen         = 6;
    dhcp->xid          = g_dhcp_xid;
    dhcp->flags        = htons(0x8000);     /* answers by broadcast */
    dhcp->ciaddr       = from;
    memcpy(dhcp->chaddr, our_mac, ETH_ALEN);
    dhcp->magic_cookie = htonl(0x63825363);

    uint8_t *opts = (uint8_t *)(dhcp) + sizeof(DhcpHeader);
    uint32_t o = 0;
    opts[o++] = DHCP_OPT_MSGTYPE;
    opts[o++] = 1;
    opts[o++] = type;
    if (type == DHCP_REQUEST && !from) {
        opts[o++] = DHCP_OPT_REQIP;
        opts[o++] = 4;
        memcpy(&opts[o], &dhcp_offered_ip, 4);
        o += 4;
        opts[o++] = DHCP_OPT_SERVERID;
        opts[o++] = 4;
        memcpy(&opts[o], &dhcp_server_id, 4);
        o += 4;
    }
    opts[o++] = 55;                         /* what we ask for: mask, router, DNS, lease time */
    opts[o++] = 4;
    opts[o++] = 1; opts[o++] = 3; opts[o++] = 6; opts[o++] = 51;
    opts[o++] = DHCP_OPT_END;

    uint32_t udp_len  = sizeof(UdpHeader) + sizeof(DhcpHeader) + o;
    uint32_t ip_total = sizeof(Ipv4Header) + udp_len;
    UdpHeader *udp = (UdpHeader *)(frame + ETH_HLEN + sizeof(Ipv4Header));
    udp->src_port = htons(DHCP_CLIENT_PORT);
    udp->dst_port = htons(DHCP_SERVER_PORT);
    udp->length   = htons((uint16_t)udp_len);

    Ipv4Header *ip = (Ipv4Header *)(frame + ETH_HLEN);
    ip->ver_ihl      = 0x45;
    ip->total_length = htons((uint16_t)ip_total);
    ip->id           = htons(__atomic_fetch_add(&ip_id_counter, 1, __ATOMIC_RELAXED));
    ip->ttl          = 64;
    ip->protocol     = IP_PROTO_UDP;
    ip->src_ip       = from;
    ip->dst_ip       = 0xFFFFFFFF;
    ip->checksum     = htons(ip_checksum(ip, sizeof(Ipv4Header)));

    nic_send(frame, ETH_HLEN + ip_total);
}

/* a message, sent again after 1 and 3 s (one lost frame is nothing on
   Wi-Fi), until its answer */
static bool dhcp_ask(uint8_t type, uint32_t from, volatile bool *answer)
{
    *answer = false;
    g_dhcp_nak = false;
    g_dhcp_want = type == DHCP_DISCOVER ? DHCP_OFFER : DHCP_ACK;
    static const uint16_t wait_ms[3] = { 1000, 2000, 3000 };
    for (int t = 0; t < 3; t++) {
        dhcp_send(type, from);
        uint64_t until = net_deadline_ms(wait_ms[t]);
        while (!net_past(until) && !*answer && !g_dhcp_nak) {
            net_wait_tick();
            net_poll();
        }
        if (*answer) return true;
        if (g_dhcp_nak) break;
    }
    g_dhcp_want = 0;
    return false;
}

bool net_dhcp_request(void)
{
    extern void random_bytes(void *buf, uint64_t len);
    random_bytes(&g_dhcp_xid, 4);
    serial_write_string("[DHCP] Sending DISCOVER\n");
    if (!dhcp_ask(DHCP_DISCOVER, 0, &dhcp_offer_received)) {
        serial_write_string("[DHCP] No OFFER received — timeout\n");
        return false;
    }
    serial_write_string("[DHCP] Sending REQUEST\n");
    if (!dhcp_ask(DHCP_REQUEST, 0, &dhcp_ack_received)) {
        serial_write_string("[DHCP] No ACK received — timeout\n");
        return false;
    }
    serial_write_string("[DHCP] Network configured successfully\n");
    return true;
}

/* the lease's length in seconds (0xFFFFFFFF: for ever) */
uint32_t net_dhcp_lease(void) { return g_lease_s; }

/* the same address for another term: 1 yes, 0 no answer, -1 refused */
int net_dhcp_renew(void)
{
    extern void random_bytes(void *buf, uint64_t len);
    if (!our_ip) return -1;
    random_bytes(&g_dhcp_xid, 4);
    if (dhcp_ask(DHCP_REQUEST, our_ip, &dhcp_ack_received)) return 1;
    return g_dhcp_nak ? -1 : 0;
}

/* ============================================================
 * ICMP Ping
 * ============================================================ */

int net_ping(uint32_t dst_ip)
{
    static uint16_t ping_seq = 0;

    uint8_t icmp_pkt[sizeof(IcmpHeader)];
    IcmpHeader *icmp;
    uint32_t i;

    icmp = (IcmpHeader *)icmp_pkt;
    icmp->type     = ICMP_TYPE_ECHO_REQUEST;
    icmp->code     = 0;
    icmp->checksum = 0;
    icmp->id       = htons(0x1234);
    icmp->seq      = htons(ping_seq++);
    icmp->checksum = htons(ip_checksum(icmp, sizeof(IcmpHeader)));

    ping_reply_received = false;

    if (!net_send_ipv4(dst_ip, IP_PROTO_ICMP, icmp_pkt, sizeof(IcmpHeader)))
        return -1;

    uint64_t ping_start = net_deadline_ms(0);
    uint64_t ping_deadline = net_deadline_ms(2000);
    for (i = 0; !net_past(ping_deadline); i++) {
        net_wait_tick();
        net_poll();
        if (ping_reply_received)  /* round trip in ms */
            return (int)((net_deadline_ms(0) - ping_start) / 1000000);
    }

    return -1;
}

/* ============================================================
 * DNS resolution
 * ============================================================ */

static void handle_dns_response(const uint8_t *data, uint32_t len)
{
    const DnsHeader *dns;
    uint32_t offset;
    uint16_t ancount;
    uint16_t qdcount;
    uint16_t i;

    if (len < sizeof(DnsHeader))
        return;

    dns = (const DnsHeader *)data;
    /* our query's answer: same id, QR set, RCODE 0 */
    if (ntohs(dns->id) != dns_query_id) return;
    if (!(ntohs(dns->flags) & 0x8000) || (ntohs(dns->flags) & 0x000F)) return;
    ancount = ntohs(dns->ancount);
    qdcount = ntohs(dns->qdcount);

    /* Skip past the header */
    offset = sizeof(DnsHeader);

    /* Skip question section */
    for (i = 0; i < qdcount; i++) {
        /* Skip QNAME (label format) */
        while (offset < len) {
            uint8_t label_len = data[offset];
            if (label_len == 0) {
                offset++;  /* skip the zero terminator */
                break;
            }
            if ((label_len & 0xC0) == 0xC0) {
                /* Compressed pointer — 2 bytes */
                offset += 2;
                break;
            }
            offset += 1 + label_len;
        }
        /* Skip QTYPE (2) + QCLASS (2) */
        offset += 4;
    }

    /* Parse answer records */
    for (i = 0; i < ancount; i++) {
        uint16_t rtype;
        uint16_t rdlength;

        if (offset >= len)
            break;

        /* Skip NAME (may be compressed) */
        while (offset < len) {
            uint8_t label_len = data[offset];
            if (label_len == 0) {
                offset++;
                break;
            }
            if ((label_len & 0xC0) == 0xC0) {
                offset += 2;
                break;
            }
            offset += 1 + label_len;
        }

        /* TYPE (2) + CLASS (2) + TTL (4) + RDLENGTH (2) = 10 bytes */
        if (offset + 10 > len)
            break;

        rtype    = (uint16_t)((uint16_t)data[offset] << 8 | data[offset + 1]);
        offset  += 2;  /* skip TYPE */
        offset  += 2;  /* skip CLASS */
        offset  += 4;  /* skip TTL */
        rdlength = (uint16_t)((uint16_t)data[offset] << 8 | data[offset + 1]);
        offset  += 2;  /* skip RDLENGTH */

        if (rtype == 1 && rdlength == 4 && offset + 4 <= len) {
            /* A record — 4-byte IPv4 address */
            memcpy(&dns_resolved_ip, &data[offset], 4);
            dns_reply_received = true;
            return;
        }

        offset += rdlength;
    }
}

bool net_dns_resolve(const char *hostname, uint32_t *out_ip)
{
    uint8_t dns_pkt[512];
    DnsHeader *dns;
    uint32_t offset;
    const char *p;
    uint32_t i;

    memset(dns_pkt, 0, sizeof(dns_pkt));

    dns = (DnsHeader *)dns_pkt;
    while (dns_waiting) net_wait_tick();   /* one query in flight at a time */
    dns_query_id   = (uint16_t)random_u32();
    dns_query_port = (uint16_t)(20000 + random_u32() % 20000);
    dns->id      = htons(dns_query_id);
    dns->flags   = htons(0x0100);  /* Standard query, recursion desired */
    dns->qdcount = htons(1);
    dns->ancount = 0;
    dns->nscount = 0;
    dns->arcount = 0;

    offset = sizeof(DnsHeader);

    /* Encode hostname as DNS label format: [len][chars]...[0] */
    p = hostname;
    while (*p) {
        const char *dot;
        uint32_t label_len;

        /* Find next dot or end of string */
        dot = p;
        while (*dot && *dot != '.')
            dot++;
        label_len = (uint32_t)(dot - p);

        if (label_len == 0 || offset + 1 + label_len >= sizeof(dns_pkt) - 5)
            return false;

        dns_pkt[offset++] = (uint8_t)label_len;
        memcpy(&dns_pkt[offset], p, label_len);
        offset += label_len;

        if (*dot == '.')
            p = dot + 1;
        else
            p = dot;
    }
    dns_pkt[offset++] = 0;  /* Terminate QNAME */

    /* QTYPE = A (1) */
    dns_pkt[offset++] = 0;
    dns_pkt[offset++] = 1;

    /* QCLASS = IN (1) */
    dns_pkt[offset++] = 0;
    dns_pkt[offset++] = 1;

    dns_reply_received = false;
    dns_resolved_ip    = 0;
    dns_waiting        = true;

    /* Send DNS query as UDP to our DNS server, port 53 */
    if (!net_send_udp(our_dns, dns_query_port, 53, dns_pkt, offset)) {
        dns_waiting = false;
        return false;
    }

    /* Poll for response */
    uint64_t dns_deadline = net_deadline_ms(3000);
    for (i = 0; !net_past(dns_deadline); i++) {
        net_wait_tick();
        net_poll();
        if (dns_reply_received) {
            dns_waiting = false;
            *out_ip = dns_resolved_ip;
            return true;
        }
    }
    dns_waiting = false;

    serial_write_string("[DNS] Resolution timeout\n");
    return false;
}

/* ============================================================
 * IP address formatting
 * ============================================================ */

void net_ip_to_str(uint32_t ip_net_order, char *buf)
{
    uint8_t *b = (uint8_t *)&ip_net_order;
    uint32_t pos = 0;
    uint32_t octet;
    int i;

    for (i = 0; i < 4; i++) {
        octet = b[i];

        if (octet >= 100) {
            buf[pos++] = (char)('0' + octet / 100);
            buf[pos++] = (char)('0' + (octet / 10) % 10);
            buf[pos++] = (char)('0' + octet % 10);
        } else if (octet >= 10) {
            buf[pos++] = (char)('0' + octet / 10);
            buf[pos++] = (char)('0' + octet % 10);
        } else {
            buf[pos++] = (char)('0' + octet);
        }

        if (i < 3)
            buf[pos++] = '.';
    }
    buf[pos] = '\0';
}

uint32_t net_str_to_ip(const char *str)
{
    uint8_t octets[4];
    int i;
    uint32_t val;
    uint32_t result;

    for (i = 0; i < 4; i++) {
        val = 0;
        while (*str >= '0' && *str <= '9') {
            val = val * 10 + (uint32_t)(*str - '0');
            str++;
        }
        octets[i] = (uint8_t)val;
        if (i < 3 && *str == '.')
            str++;
    }

    memcpy(&result, octets, 4);
    return result;
}
