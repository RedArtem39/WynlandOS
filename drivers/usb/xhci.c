/*
 * WynlandOS - xHCI (USB 3) host controller driver
 *
 * Polled, no MSI: per controller one command ring, one event ring, one
 * interrupter. Every xHCI controller found is driven (a Ryzen desktop has
 * three to five: the CPU's own and the chipset's), and hubs below them,
 * up to five deep. Enumeration is synchronous; HID reports and hub port
 * changes are drained by one kernel thread, mass storage transfers wait
 * for their transfer event in place.
 */

#include <wynland/kmutex.h>
#include "usb_internal.h"
#include <wynland/pci.h>
#include <wynland/vmm.h>
#include <wynland/pmm.h>
#include <wynland/memlayout.h>
#include <wynland/sched.h>
#include <wynland/vfs.h>

extern void serial_write_string(const char *s);
extern void uint_to_hex(uint64_t v, char *buf);

#define R32(p)   (*(volatile uint32_t *)(p))
#define W32(p,v) (*(volatile uint32_t *)(p) = (uint32_t)(v))

#define USBSTS_HCH  (1u << 0)
#define USBSTS_CNR  (1u << 11)
#define USBCMD_RUN  (1u << 0)
#define USBCMD_HCRST (1u << 1)

#define PORTSC_CCS  (1u << 0)
#define PORTSC_PED  (1u << 1)
#define PORTSC_PR   (1u << 4)
#define PORTSC_PP   (1u << 9)
#define PORTSC_CSC  (1u << 17)
#define PORTSC_CHG  0x00FE0000u

/* hub class requests (USB 2.0 11.24, USB 3.2 10.16) */
#define HUB_PORT_RESET      4
#define HUB_PORT_POWER      8
#define HUB_C_CONNECTION    16
#define HUB_C_ENABLE        17
#define HUB_C_RESET         20
#define HUB_C_LINK_STATE    25
#define HUB_C_CONFIG_ERROR  26
#define HUB_C_BH_RESET      29

UsbDev g_usb_devs[USB_MAX_DEVS];
UsbDev *g_usb_storage;

static UsbHc     g_hcs[USB_MAX_HCS];
static uint32_t  g_nhcs;
static uint8_t  *g_cfg_buf;
static uint64_t  g_cfg_buf_phys;
static uint8_t  *g_ctl_buf;
static uint64_t  g_ctl_buf_phys;
Spinlock         g_usb_lock;
static bool      g_up;
static bool      g_usb_ac64 = true;     /* every controller takes 64-bit addresses */
static bool      g_usb_one;             /* boot.cfg "usb=one": the first controller, no hubs (as before 2026-12-05) */

static volatile bool     g_ctl_done;
static UsbHc * volatile  g_ctl_hc;
static volatile uint8_t  g_ctl_slot;
static volatile uint32_t g_ctl_code;

static volatile bool     g_bulk_done;
static UsbHc * volatile  g_bulk_hc;
static volatile uint8_t  g_bulk_slot;
static volatile uint8_t  g_bulk_ep_in;
static volatile uint8_t  g_bulk_ep_out;
static volatile uint32_t g_bulk_code;

void usb_log(const char *s)
{
    serial_write_string("USB: ");
    serial_write_string(s);
    serial_write_string("\r\n");
}

void usb_log_hex(const char *s, uint64_t v)
{
    char b[20];
    serial_write_string("USB: ");
    serial_write_string(s);
    uint_to_hex(v, b);
    serial_write_string(b);
    serial_write_string("\r\n");
}

/* a log line built in pieces: text, hex with a fixed width, decimal */
typedef struct { char b[256]; uint32_t n; } UsbLine;

static void ul_s(UsbLine *l, const char *s)
{
    while (*s && l->n < sizeof l->b - 3) l->b[l->n++] = *s++;
}

static void ul_x(UsbLine *l, uint64_t v, int digits)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = digits - 1; i >= 0 && l->n < sizeof l->b - 3; i--)
        l->b[l->n++] = hx[(v >> (i * 4)) & 0xF];
}

static void ul_d(UsbLine *l, uint64_t v)
{
    char t[24]; int k = 0;
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 23);
    while (k && l->n < sizeof l->b - 3) l->b[l->n++] = t[--k];
}

static void ul_end(UsbLine *l)
{
    l->b[l->n++] = '\r';
    l->b[l->n++] = '\n';
    l->b[l->n] = 0;
    serial_write_string("USB: ");
    serial_write_string(l->b);
    l->n = 0;
}

void *usb_pages(uint32_t count, uint64_t *phys)
{
    void *p = pmm_alloc_contiguous(count);
    if (!p) return NULL;
    void *v = P2V((uint64_t)(uintptr_t)p);
    memset(v, 0, (size_t)count * PAGE_SIZE);
    if (phys) {
        *phys = (uint64_t)(uintptr_t)p;
        if (!g_usb_ac64 && *phys >= 0x100000000ULL)
            usb_log("WARNING: xHCI has no 64-bit DMA but ring is above 4GB");
    }
    return v;
}

static inline uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* The kernel's clock, not the bare TSC: a wait that gives the core away
   (usb_relax) may go on on another, and the cores' TSCs need not agree. On
   a laptop three of them ran 196 ms ahead of the boot core: a thread that
   moved to it in the middle of a write saw time go back, the unsigned
   difference came out huge, and a transfer still under way was "timed
   out" -- the stick never took a command after that, and whoever waited
   for it stopped the machine. Signed, too: the
   correction is good to a fraction of a microsecond, not to nothing. */
uint64_t usb_tsc(void)
{
    extern uint64_t sched_clock_ns(void);
    return sched_clock_ns() * 5;
}

uint64_t g_usb_cap;    /* no wait longer than this (the last log of a stuck machine: kernel/sticklog.c); 0: as asked */
bool usb_past(uint64_t start, uint64_t limit)
{
    if (g_usb_cap && limit > g_usb_cap) limit = g_usb_cap;
    return (int64_t)(usb_tsc() - start) > (int64_t)limit;
}

static void usb_spin(void)
{
    __asm__ volatile("pause");
}

/* A wait that lets the rest of the machine run: the core given up once a
   millisecond. These waits used to spin with interrupts off -- a phone's
   port reset (20-300 ms) or a control transfer stopped the boot core's
   clock, and with it every key and frame (the stall watchdog caught
   usb_control). */
bool g_usb_no_relax;   /* a panic's flush (kernel/sticklog.c): no scheduler */
static bool g_usb_may_sleep;   /* the boot is past usb_init(): the waits sleep */
void usb_relax(uint64_t *last_ns)
{
    extern uint64_t sched_clock_ns(void);
    extern void sched_yield(void);
    if (g_usb_no_relax) return;
    uint64_t now = sched_clock_ns();
    if (now - *last_ns < 1000000ull) return;
    *last_ns = now;
    /* Asleep, not just out of the way: with nothing else to run here a
       yield came straight back, and the wait spun on. */
    if (g_usb_may_sleep) sched_sleep_ms(1);
    else sched_yield();
}

static void usb_delay_ms(uint32_t ms)
{
    extern uint64_t sched_clock_ns(void);
    uint64_t start = usb_tsc(), relaxed = sched_clock_ns();
    uint64_t limit = (uint64_t)ms * 5000000ULL;
    while (!usb_past(start, limit)) {
        usb_spin();
        if (ms > 1) usb_relax(&relaxed);
    }
}

void usb_ring_init(UsbRing *r, uint64_t phys)
{
    r->phys = phys;
    r->enq = 0;
    r->ccs = 1;
    if (r->trb) {
        UsbTrb *l = &r->trb[USB_TRBS - 1];
        l->param = phys;
        l->status = 0;
        l->control = (6u << 10) | (1u << 1) | 1u;
    }
}

void usb_ring_push(UsbRing *r, uint64_t param, uint32_t status, uint32_t control)
{
    if (r->enq >= USB_TRBS - 1) {
        UsbTrb *l = &r->trb[USB_TRBS - 1];
        l->param = r->phys;
        l->status = 0;
        l->control = (6u << 10) | (1u << 1) | r->ccs;
        __sync_synchronize();
        r->enq = 0;
        r->ccs ^= 1;
    }
    UsbTrb *t = &r->trb[r->enq++];
    t->param = param;
    t->status = status;
    t->control = control | r->ccs;
    __sync_synchronize();
}

/* a device's doorbell: `target` is the endpoint id */
void usb_db(UsbDev *d, uint32_t target)
{
    if (!d || !d->hc || !d->hc->db) return;
    W32(d->hc->db + (uint32_t)d->slot * 4u, target & 0xFFu);
}

void usb_enqueue(UsbDev *d, UsbRing *r, uint64_t param, uint32_t status, uint32_t control,
                 uint32_t target)
{
    uint64_t fl = spin_lock_irqsave(&g_usb_lock);
    usb_ring_push(r, param, status, control);
    usb_db(d, target);
    spin_unlock_irqrestore(&g_usb_lock, fl);
}

static UsbDev *dev_by_slot(UsbHc *hc, uint8_t slot)
{
    for (uint32_t i = 0; i < USB_MAX_DEVS; i++) {
        UsbDev *d = &g_usb_devs[i];
        if (d->used && d->hc == hc && d->slot == slot) return d;
    }
    return NULL;
}

/* a hub's status-change report: which ports changed. The transfer is
   queued again by port_scan once they are looked at. */
static void hub_event(UsbDev *d, uint32_t code, uint32_t resid)
{
    if (code == 1 || code == 13) {
        uint32_t len = resid <= d->hub_maxp ? d->hub_maxp - resid : 0;
        uint32_t bits = 0;
        for (uint32_t i = 0; i < len && i < 4; i++) bits |= (uint32_t)d->hub_buf[i] << (i * 8);
        d->hub_bits |= bits;
    } else {
        /* the endpoint halted: the hub's ports are polled from now on */
        d->hub_ep = 0;
        d->hub_bits = 0xFFFFFFFFu;
    }
    d->hub_pending = true;
}

static void drain_hc_locked(UsbHc *hc)
{
    UsbRing *er = &hc->ev_ring;
    for (;;) {
        UsbTrb *e = &er->trb[er->enq];
        if ((e->control & 1u) != er->ccs) break;
        __sync_synchronize();

        uint32_t p2 = e->status;
        uint32_t p3 = e->control;
        uint32_t type = (p3 >> 10) & 0x3F;
        uint32_t code = (p2 >> 24) & 0xFF;
        uint8_t  slot = (uint8_t)((p3 >> 24) & 0xFF);
        uint8_t  ep   = (uint8_t)((p3 >> 16) & 0x1F);
        uint32_t resid = p2 & 0xFFFFFF;

        er->enq++;
        if (er->enq >= USB_TRBS) {
            er->enq = 0;
            er->ccs ^= 1;
        }

        if (type == 33) {                       /* command completion */
            hc->cmd_slot = slot;
            hc->cmd_code = code;
            hc->cmd_done = true;
        } else if (type == 32) {                /* transfer event */
            if (ep == 1 && hc == g_ctl_hc && slot == g_ctl_slot) {
                g_ctl_code = code;
                g_ctl_done = true;
            } else if (hc == g_bulk_hc && slot == g_bulk_slot &&
                       (ep == g_bulk_ep_in || ep == g_bulk_ep_out)) {
                g_bulk_code = code;
                g_bulk_done = true;
            } else {
                UsbDev *d = dev_by_slot(hc, slot);
                if (!d) continue;
                if (usb_net_event(d, ep, code, resid)) {
                    /* the network device's */
                } else if (d->is_hub && d->hub_ep && ep == d->hub_ep) {
                    hub_event(d, code, resid);
                } else if (d->hid_kind) {
                    usb_hid_event(d, code, resid);
                }
            }
        }
        /* type 34: port status change, port_scan reads PORTSC itself */
    }

    uint64_t erdp = er->phys + (uint64_t)er->enq * 16u;
    W32(hc->rt + 0x38, (uint32_t)erdp | 8u);
    W32(hc->rt + 0x3C, (uint32_t)(erdp >> 32));
}

void usb_drain(void)
{
    uint64_t fl = spin_lock_irqsave(&g_usb_lock);
    for (uint32_t i = 0; i < g_nhcs; i++)
        if (g_hcs[i].up) drain_hc_locked(&g_hcs[i]);
    spin_unlock_irqrestore(&g_usb_lock, fl);
}

static void port_scan(void);

void usb_poll_thread(void *arg)
{
    (void)arg;
    for (uint32_t n = 0;; n++) {
        usb_drain();
        usb_hid_poll();
        if (n % 64 == 0) port_scan();           /* ~8 times a second: plugged in, pulled out (a phone
                                                   switching mode gives up after a second or two) */
        sched_sleep_ms(2);
    }
}

/* One command and one control transfer at a time: their answers and the
   transfer's buffer are the controller's and the driver's only ones, and the
   poll thread (a device plugged in), the stick's users (its recovery) and
   the network over USB all ask. The innermost mutex; not in a flush without
   the scheduler (g_usb_no_relax): it may be what is stuck. */
static KMutex g_ask = KMUTEX_INIT("usb control");
static bool ask_begin(void)
{
    if (g_usb_no_relax) return false;
    kmutex_lock(&g_ask);
    return true;
}
static void ask_end(const bool *had) { if (*had) kmutex_unlock(&g_ask); }
#define ASKING __attribute__((cleanup(ask_end), unused)) const bool asking_ = ask_begin()

/* a command TRB: `control` is its third dword (type, slot, endpoint...) */
static uint32_t usb_cmd_raw(UsbHc *hc, uint32_t control, uint64_t ptr, uint32_t *out_slot)
{
    ASKING;
    uint64_t fl = spin_lock_irqsave(&g_usb_lock);
    hc->cmd_done = false;
    usb_ring_push(&hc->cmd_ring, ptr, 0, control);
    W32(hc->db, 0);                             /* doorbell 0: the command ring */
    spin_unlock_irqrestore(&g_usb_lock, fl);

    extern uint64_t sched_clock_ns(void);
    uint64_t start = usb_tsc(), relaxed = sched_clock_ns();
    while (!hc->cmd_done) {
        usb_drain();
        if (usb_past(start, 10000000000ULL))
            return 0xFFFFFFFFu;
        usb_spin();
        usb_relax(&relaxed);
    }
    if (out_slot) *out_slot = hc->cmd_slot;
    return hc->cmd_code;
}

uint32_t usb_cmd(UsbHc *hc, uint32_t type, uint32_t slot, uint64_t ptr, uint32_t *out_slot)
{
    return usb_cmd_raw(hc, (type << 10) | (slot << 24), ptr, out_slot);
}

/* An endpoint that halted (a STALL, a transaction error) or timed out,
   usable again: Reset Endpoint (halted) or Stop Endpoint (still running,
   a transfer pending), its ring's dequeue moved past everything queued,
   and the device's own halt cleared (CLEAR_FEATURE ENDPOINT_HALT). */
static void usb_recover_ep(UsbDev *d, uint8_t ep_id, UsbRing *ring, bool halted)
{
    ASKING;
    uint32_t ep = ((uint32_t)ep_id << 16) | ((uint32_t)d->slot << 24);
    usb_cmd_raw(d->hc, (halted ? 14u : 15u) << 10 | ep, 0, NULL);

    uint64_t fl = spin_lock_irqsave(&g_usb_lock);
    if (ring->enq >= USB_TRBS - 1) {          /* at the link TRB: the next lap */
        ring->enq = 0;
        ring->ccs ^= 1;
    }
    uint64_t deq = (ring->phys + (uint64_t)ring->enq * 16u) | ring->ccs;
    spin_unlock_irqrestore(&g_usb_lock, fl);
    usb_cmd_raw(d->hc, (16u << 10) | ep, deq, NULL);

    uint16_t addr = (uint16_t)((ep_id >> 1) | ((ep_id & 1u) ? 0x80u : 0u));
    if (ep_id != 1)                            /* ep0: a STALL is the answer, not a halt */
        usb_control(d, 0x02, 1, 0, addr, NULL, 0, false);
    usb_log_hex(halted ? "endpoint halted, reset: ep=" : "endpoint timed out, stopped: ep=", ep_id);
}

/* an endpoint started afresh, whatever it was at (a storage device's reset
   recovery) */
void usb_restart_ep(UsbDev *d, uint8_t ep_id, UsbRing *ring) { usb_recover_ep(d, ep_id, ring, false); }

bool usb_control(UsbDev *d, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                 void *buf, uint16_t len, bool in)
{
    ASKING;
    if (len > 512) len = 512;
    if (len && !in) memcpy(g_ctl_buf, buf, len);
    if (len && in) memset(g_ctl_buf, 0, len);   /* a short answer: the rest reads as zero */

    uint64_t fl = spin_lock_irqsave(&g_usb_lock);
    g_ctl_hc = d->hc;
    g_ctl_slot = d->slot;
    g_ctl_done = false;

    uint64_t setup = (uint64_t)(rt | (req << 8) | ((uint32_t)val << 16)) |
                     ((uint64_t)(idx | ((uint32_t)len << 16)) << 32);
    uint32_t styp = len ? (in ? (3u << 16) : (2u << 16)) : 0;
    usb_ring_push(&d->ep0, setup, 8, (2u << 10) | (1u << 6) | styp);

    if (len)
        usb_ring_push(&d->ep0, g_ctl_buf_phys, len,
                      (3u << 10) | (in ? (1u << 16) : 0));

    usb_ring_push(&d->ep0, 0, 0,
                  (4u << 10) | (1u << 5) |
                  ((len && in) ? 0 : (1u << 16)));
    usb_db(d, 1);
    spin_unlock_irqrestore(&g_usb_lock, fl);

    extern uint64_t sched_clock_ns(void);
    uint64_t start = usb_tsc(), relaxed = sched_clock_ns();
    while (!g_ctl_done) {
        usb_drain();
        if (usb_past(start, 10000000000ULL)) return false;
        usb_spin();
        usb_relax(&relaxed);
    }
    if (g_ctl_code == 6) {                     /* a STALL halts ep0 too: usable again */
        usb_recover_ep(d, 1, &d->ep0, true);
        return false;
    }
    if (g_ctl_code != 1 && g_ctl_code != 13) return false;
    if (len && in) memcpy(buf, g_ctl_buf, len);
    return true;
}

bool usb_get_desc(UsbDev *d, uint8_t type, uint8_t index, void *buf, uint16_t len)
{
    return usb_control(d, 0x80, 6, (uint16_t)((type << 8) | index), 0, buf, len, true);
}

bool usb_set_config(UsbDev *d, uint8_t value)
{
    return usb_control(d, 0x00, 9, value, 0, NULL, 0, false);
}

/* SET_PROTOCOL (0 boot, 1 report), then SET_IDLE 0. (It always asked for
   the boot protocol: a mouse read by its report descriptor sent boot
   reports -- with a report ID, every one was thrown away: a still cursor.) */
bool usb_set_protocol(UsbDev *d, uint8_t iface, uint8_t proto)
{
    return usb_control(d, 0x21, 0x0B, proto ? 1 : 0, iface, NULL, 0, false) &&
           usb_control(d, 0x21, 0x0A, 0, iface, NULL, 0, false);
}

/* The slot context (xHCI 6.2.2): where the device is (route string, root
   port), its speed, the transaction translator a LS/FS device behind a
   high-speed hub goes through, and for a hub its ports and TT think time. */
static void fill_slot(UsbDev *d, uint8_t *s, uint32_t entries)
{
    *(uint32_t *)(s + 0) = (d->route & 0xFFFFFu) | ((uint32_t)d->speed << 20) |
                           (d->is_hub ? (1u << 26) : 0) | (entries << 27);
    *(uint32_t *)(s + 4) = ((uint32_t)d->port << 16) |
                           (d->is_hub ? ((uint32_t)d->hub_nports << 24) : 0);
    *(uint32_t *)(s + 8) = (uint32_t)d->tt_slot | ((uint32_t)d->tt_port << 8) |
                           (d->is_hub ? ((uint32_t)d->hub_ttt << 16) : 0);
}

static bool address_device(UsbDev *d)
{
    uint32_t cs = d->hc->ctx_stride;
    memset(d->ctx, 0, PAGE_SIZE);
    memset(d->in, 0, PAGE_SIZE);

    uint32_t *icc = (uint32_t *)d->in;
    icc[1] = 3u;                                /* slot + EP0 */

    fill_slot(d, d->in + cs, 1);

    uint8_t *ep0 = d->in + 2u * cs;
    *(uint32_t *)(ep0 + 0) = 0;
    *(uint32_t *)(ep0 + 4) = ((uint32_t)d->ep0_maxp << 16) | (4u << 3) | (3u << 1);
    *(uint64_t *)(ep0 + 8) = d->ep0.phys | 1u;
    *(uint32_t *)(ep0 + 16) = 8;

    d->hc->dcbaa[d->slot] = d->ctx_phys;
    __sync_synchronize();

    return usb_cmd(d->hc, 11, d->slot, d->in_phys, NULL) == 1;
}

bool usb_configure_ep(UsbDev *d, uint8_t ep_id, uint8_t type, uint16_t maxp,
                      uint8_t interval, UsbRing *ring)
{
    uint32_t cs = d->hc->ctx_stride;
    memset(d->in, 0, PAGE_SIZE);

    uint32_t *icc = (uint32_t *)d->in;
    icc[1] = 1u | (1u << ep_id);

    /* Context Entries: the highest endpoint so far (a lower one would
       drop the others) */
    if (ep_id > d->max_ep) d->max_ep = ep_id;
    fill_slot(d, d->in + cs, d->max_ep);

    uint8_t *ep = d->in + (uint32_t)(ep_id + 1) * cs;
    *(uint32_t *)(ep + 0) = (uint32_t)interval << 16;
    *(uint32_t *)(ep + 4) = ((uint32_t)maxp << 16) | ((uint32_t)type << 3) | (3u << 1);
    *(uint64_t *)(ep + 8) = ring->phys | 1u;
    /* Average TRB Length; a periodic endpoint also its Max ESIT Payload
       (the bytes per service interval -- some controllers refuse 0) */
    bool periodic = type == 1 || type == 3 || type == 5 || type == 7;
    *(uint32_t *)(ep + 16) = maxp | (periodic ? ((uint32_t)maxp << 16) : 0);

    __sync_synchronize();
    return usb_cmd(d->hc, 12, d->slot, d->in_phys, NULL) == 1;
}

bool usb_bulk_xfer(UsbDev *d, uint8_t ep_id, UsbRing *ring, uint64_t phys,
                   uint32_t len, bool in, uint32_t timeout_ms)
{
    /* A TRB's buffer must not cross a 64 KB boundary (xHCI 4.11.7.1): one
       Normal TRB per piece, chained (CH), the event on the last (IOC) or
       on a short packet (ISP); TD Size: the packets still to come. */
    uint32_t maxp = in ? d->st_maxp_in : d->st_maxp_out;
    if (!maxp) maxp = 512;
    uint64_t fl = spin_lock_irqsave(&g_usb_lock);
    g_bulk_hc = d->hc;
    g_bulk_slot = d->slot;
    g_bulk_ep_in  = in ? ep_id : 0xFF;
    g_bulk_ep_out = in ? 0xFF : ep_id;
    g_bulk_done = false;
    uint64_t p = phys;
    uint32_t left = len;
    do {
        uint32_t room = 0x10000u - (uint32_t)(p & 0xFFFFu);
        uint32_t n = left < room ? left : room;
        uint32_t after = left - n;
        uint32_t td = (after + maxp - 1) / maxp;
        if (td > 31) td = 31;
        bool last = after == 0;
        usb_ring_push(ring, p, n | (td << 17),
                      (1u << 10) | (1u << 2) | (last ? (1u << 5) : (1u << 4)));
        p += n;
        left = after;
    } while (left);
    usb_db(d, ep_id);
    spin_unlock_irqrestore(&g_usb_lock, fl);

    /* the stick's answer (1-50 ms a write, 100+ while it tidies itself) */
    extern uint64_t sched_clock_ns(void);
    uint64_t start = usb_tsc(), relaxed = sched_clock_ns();
    uint64_t limit = (uint64_t)timeout_ms * 5000000ULL;
    while (!g_bulk_done) {
        usb_drain();
        if (usb_past(start, limit)) {
            usb_recover_ep(d, ep_id, ring, false);
            return false;
        }
        usb_spin();
        usb_relax(&relaxed);
    }
    if (g_bulk_code == 1 || g_bulk_code == 13) return true;
    if (g_bulk_code == 6 || g_bulk_code == 4)     /* STALL, transaction error */
        usb_recover_ep(d, ep_id, ring, true);
    return false;
}

/* ------------------------------------------------------------------ */
/* devices: where they are, found, let go                              */

static volatile uint8_t *portsc(UsbHc *hc, uint32_t port)
{
    return hc->op + 0x400u + (port - 1u) * 0x10u;
}

/* a root port's PORTSC on the log, with what happened to it */
static void port_say(UsbHc *hc, uint32_t port, const char *what, uint32_t v)
{
    UsbLine l = { .n = 0 };
    ul_s(&l, "xHCI #"); ul_d(&l, (uint64_t)hc->idx); ul_s(&l, " port "); ul_d(&l, port);
    ul_s(&l, ": "); ul_s(&l, what); ul_s(&l, ", PORTSC="); ul_x(&l, v, 8);
    ul_end(&l);
}

static int reset_port(UsbHc *hc, uint32_t port)
{
    volatile uint8_t *p = portsc(hc, port);
    uint32_t v = R32(p);

    /* Firmware may leave the port unpowered; bring it up, then give a
       just-powered device time to attach. A powered empty port is empty. */
    bool powered_now = false;
    if (!(v & PORTSC_PP)) {
        W32(p, v | PORTSC_PP);
        for (int i = 0; i < 200 && !(R32(p) & PORTSC_PP); i++)
            usb_delay_ms(1);
        v = R32(p);
        powered_now = true;
    }
    if (powered_now) {
        for (int i = 0; i < 100 && !(v & PORTSC_CCS); i++) {
            usb_delay_ms(1);
            v = R32(p);
        }
    }
    if (!(v & PORTSC_CCS)) return 0;
    uint32_t before = v;

    W32(p, v & ~PORTSC_PED);                    /* ack stale change bits */
    usb_spin();

    v = R32(p);
    W32(p, (v & ~PORTSC_PED) | PORTSC_PR);

    /* the reset: USB 2 drives it 50 ms, USB 3 a link retrain; then the
       port enables itself (PED) -- some controllers clear PR a moment
       before, the port was read too early (a Ryzen's chipset ports) */
    int i;
    for (i = 0; i < 500 && (R32(p) & PORTSC_PR); i++) usb_delay_ms(1);
    if (R32(p) & PORTSC_PR) {
        port_say(hc, port, "reset did not finish in 500 ms", R32(p));
        return 0;
    }
    for (i = 0; i < 100 && !(R32(p) & PORTSC_PED) && (R32(p) & PORTSC_CCS); i++) usb_delay_ms(1);
    usb_delay_ms(20);                           /* USB3 link training; USB 2: reset recovery */

    v = R32(p);
    W32(p, v & ~PORTSC_PED);                    /* ack PRC, CSC... */
    usb_spin();
    v = R32(p);
    if (!(v & PORTSC_CCS)) {
        port_say(hc, port, "the device went away in its reset", v);
        return 0;
    }
    if (!(v & PORTSC_PED)) {
        port_say(hc, port, "not enabled after the reset (before it:)", before);
        port_say(hc, port, "not enabled after the reset", v);
        return 0;
    }
    int speed = (int)((v >> 10) & 0xF);
    if (!speed) {
        port_say(hc, port, "enabled, but no speed", v);
        return 0;
    }
    return speed;
}

/* the device on a root port (parent NULL) or on a hub's port */
static UsbDev *dev_at(UsbHc *hc, UsbDev *parent, uint32_t port)
{
    for (uint32_t i = 0; i < USB_MAX_DEVS; i++) {
        UsbDev *d = &g_usb_devs[i];
        if (!d->used || d->hc != hc || d->parent != parent) continue;
        if (parent ? d->hub_port == port : d->port == port) return d;
    }
    return NULL;
}

static UsbDev *dev_alloc(UsbHc *hc, uint8_t slot)
{
    for (uint32_t i = 0; i < USB_MAX_DEVS; i++) {
        if (!g_usb_devs[i].used) {
            memset(&g_usb_devs[i], 0, sizeof(UsbDev));
            g_usb_devs[i].used = true;
            g_usb_devs[i].hc = hc;
            g_usb_devs[i].slot = slot;
            return &g_usb_devs[i];
        }
    }
    return NULL;
}

/* the configuration in g_cfg_buf has an interface of this class */
static bool cfg_has_class(uint32_t total, uint8_t cls)
{
    for (uint32_t off = 0; off + 9 <= total; ) {
        uint8_t blen = g_cfg_buf[off];
        if (blen < 2) break;
        if (g_cfg_buf[off + 1] == 4 && g_cfg_buf[off + 5] == cls) return true;
        off += blen;
    }
    return false;
}

/* the configuration in g_cfg_buf has an interface we drive */
static bool cfg_known(uint32_t total)
{
    for (uint32_t off = 0; off + 9 <= total; ) {
        uint8_t blen = g_cfg_buf[off];
        if (blen < 2) break;
        if (g_cfg_buf[off + 1] == 4) {
            uint8_t c = g_cfg_buf[off + 5], sc = g_cfg_buf[off + 6], pr = g_cfg_buf[off + 7];
            if (c == 3 || c == 8 || c == 9 || (c == 0xE0 && sc == 1 && pr == 3) || (c == 2 && (sc == 6 || (sc == 2 && pr == 0xFF))))
                return true;
        }
        off += blen;
    }
    return false;
}

/* a device that failed half way: its slot back to the controller */
static void drop_dev(UsbDev *d)
{
    usb_cmd(d->hc, 10, d->slot, 0, NULL);       /* Disable Slot */
    d->hc->dcbaa[d->slot] = 0;
    d->used = false;
}

/* the boot stick is somewhere below (a hub with it is never let go) */
static bool tree_has_storage(UsbDev *d)
{
    if (d == g_usb_storage) return true;
    for (uint32_t i = 0; i < USB_MAX_DEVS; i++) {
        UsbDev *c = &g_usb_devs[i];
        if (c->used && c->parent == d && tree_has_storage(c)) return true;
    }
    return false;
}

/* a device gone (and, a hub, all below it) */
static void drop_tree(UsbDev *d)
{
    for (uint32_t i = 0; i < USB_MAX_DEVS; i++) {
        UsbDev *c = &g_usb_devs[i];
        if (c->used && c->parent == d) drop_tree(c);
    }
    usb_net_gone(d);
    d->hid_started = false;
    d->hub_ep = 0;
    drop_dev(d);
}

/* where a device sits, for the log: "xHCI #1 port 3" or "... hub port 2" */
static void ul_where(UsbLine *l, UsbHc *hc, UsbDev *parent, uint32_t port)
{
    ul_s(l, "xHCI #"); ul_d(l, (uint64_t)hc->idx);
    ul_s(l, " port "); ul_d(l, parent ? parent->port : port);
    if (parent) {
        ul_s(l, " route "); ul_x(l, parent->route | ((uint32_t)(port > 15 ? 15 : port) << (4 * parent->depth)), 5);
    }
}

static const char *speed_name(int s)
{
    switch (s) {
    case 1: return "full";
    case 2: return "low";
    case 3: return "high";
    case 4: return "super";
    case 5: return "super+";
    default: return "?";
    }
}

static bool enumerate(UsbHc *hc, UsbDev *parent, uint32_t port, int speed);

/* A device on a root port. Address Device may fail the first time (a
   phone, still settling): its slot dropped, the port reset again, up to
   3 tries. */
static void probe_root(UsbHc *hc, uint32_t port)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        int speed = reset_port(hc, port);
        if (!speed) return;
        if (enumerate(hc, NULL, port, speed)) return;
        usb_delay_ms(150);
    }
}

/* ------------------------------------------------------------------ */
/* hubs                                                                */

static void hub_say(UsbDev *h, uint32_t port, const char *what, uint16_t st, uint16_t ch);

static bool hub_port_status(UsbDev *h, uint32_t port, uint16_t *st, uint16_t *ch)
{
    uint8_t b[4] = { 0 };
    if (!usb_control(h, 0xA3, 0, 0, (uint16_t)port, b, 4, true)) return false;
    *st = le16(b);
    *ch = le16(b + 2);
    return true;
}

static void hub_clear(UsbDev *h, uint32_t port, uint16_t feature)
{
    usb_control(h, 0x23, 1, feature, (uint16_t)port, NULL, 0, false);
}

/* a hub port reset; the speed of what is on it (xHCI's numbering), 0: nothing */
static int hub_port_reset(UsbDev *h, uint32_t port)
{
    uint16_t st = 0, ch = 0;
    if (!usb_control(h, 0x23, 3, HUB_PORT_RESET, (uint16_t)port, NULL, 0, false)) {
        hub_say(h, port, "SET_FEATURE(PORT_RESET) failed", 0, 0);
        return 0;
    }
    bool done = false;
    for (int i = 0; i < 50 && !done; i++) {
        usb_delay_ms(10);
        if (!hub_port_status(h, port, &st, &ch)) return 0;
        done = !(st & (1u << 4)) && (ch & (1u << 4));
    }
    if (ch & (1u << 4)) hub_clear(h, port, HUB_C_RESET);
    if (h->hub_ss && (ch & (1u << 5))) hub_clear(h, port, HUB_C_BH_RESET);
    usb_delay_ms(10);                           /* reset recovery (USB 2.0 7.1.7.5) */
    if (!hub_port_status(h, port, &st, &ch)) return 0;
    if (!(st & 1u) || !(st & 2u)) {             /* not connected, not enabled */
        hub_say(h, port, "not enabled after the reset", st, ch);
        return 0;
    }
    if (h->hub_ss) return 4;
    if (st & (1u << 9)) return 2;               /* low speed */
    if (st & (1u << 10)) return 3;              /* high speed */
    return 1;
}

static void probe_hub_port(UsbDev *h, uint32_t port)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        int speed = hub_port_reset(h, port);
        if (!speed) return;
        if (enumerate(h->hc, h, port, speed)) return;
        usb_delay_ms(150);
    }
}

/* One port of a hub looked at: its change bits cleared, a device that
   left let go, one that came probed. `all`: a port with a device and no
   device of ours on it is probed even without a change bit (the first
   look, or the hub's endpoint halted). */
static void hub_say(UsbDev *h, uint32_t port, const char *what, uint16_t st, uint16_t ch)
{
    UsbLine l = { .n = 0 };
    ul_s(&l, "hub slot "); ul_d(&l, h->slot); ul_s(&l, " port "); ul_d(&l, port);
    ul_s(&l, ": "); ul_s(&l, what);
    ul_s(&l, ", status "); ul_x(&l, st, 4); ul_s(&l, " change "); ul_x(&l, ch, 4);
    ul_end(&l);
}

static void hub_port_check(UsbDev *h, uint32_t port, bool all)
{
    uint16_t st = 0, ch = 0;
    if (!hub_port_status(h, port, &st, &ch)) {
        hub_say(h, port, "GET_STATUS failed", 0, 0);
        return;
    }
    if (all) hub_say(h, port, (st & 1u) ? "connected" : "empty", st, ch);
    if (ch & 1u) hub_clear(h, port, HUB_C_CONNECTION);
    if (h->hub_ss) {
        if (ch & (1u << 5)) hub_clear(h, port, HUB_C_BH_RESET);
        if (ch & (1u << 6)) hub_clear(h, port, HUB_C_LINK_STATE);
        if (ch & (1u << 7)) hub_clear(h, port, HUB_C_CONFIG_ERROR);
    } else if (ch & 2u) {
        hub_clear(h, port, HUB_C_ENABLE);
    }
    if (ch & (1u << 4)) hub_clear(h, port, HUB_C_RESET);

    bool conn = st & 1u, en = (st & 2u) != 0;
    UsbDev *d = dev_at(h->hc, h, port);
    if (!(ch & 1u) && !(d && !conn) && !(all && conn && !d)) return;
    if (d && conn && en) return;                /* a change with no disconnect */
    if (d) {
        if (tree_has_storage(d)) return;
        UsbLine l = { .n = 0 };
        ul_s(&l, conn ? "device replaced: " : "device pulled out: ");
        ul_where(&l, h->hc, h, port);
        ul_end(&l);
        drop_tree(d);
    }
    if (conn) {
        if (!all) {
            sched_sleep_ms(150);                /* contacts settling (USB 2.0 7.1.7.3) */
            if (!hub_port_status(h, port, &st, &ch) || !(st & 1u)) return;
        }
        probe_hub_port(h, port);
    }
}

static void hub_submit(UsbDev *h)
{
    h->hub_pending = false;
    usb_enqueue(h, &h->hub_ring, h->hub_buf_phys, h->hub_maxp,
                (1u << 10) | (1u << 5), h->hub_ep);
}

/* an interrupt endpoint's interval as xHCI wants it: 2^n x 125 us */
static uint8_t xhci_interval(int speed, uint8_t interval)
{
    if (speed >= 3) {
        uint8_t e = interval ? (uint8_t)(interval - 1) : 0;
        return e > 15 ? 15 : e;
    }
    uint32_t ms = interval ? interval : 1, e = 0;
    while ((2u << e) <= ms) e++;               /* floor(log2(ms)) */
    e += 3;                                    /* 8 x 125 us per ms */
    return (uint8_t)(e > 10 ? 10 : e);
}

/* A hub, addressed, its configuration in g_cfg_buf: configured, the
   controller told it is a hub, its ports powered, what is on them probed. */
static void hub_setup(UsbDev *h)
{
    /* its status-change endpoint, before g_cfg_buf is reused by the ports */
    uint8_t ep_addr = 0, interval = 0;
    uint16_t maxp = 0;
    uint16_t total = le16(g_cfg_buf + 2);
    if (total > 512) total = 512;
    for (uint32_t off = 0; off + 2 <= total; ) {
        uint8_t blen = g_cfg_buf[off];
        if (blen < 2) break;
        if (g_cfg_buf[off + 1] == 5 && blen >= 7 && (g_cfg_buf[off + 3] & 3) == 3 &&
            (g_cfg_buf[off + 2] & 0x80)) {
            ep_addr = g_cfg_buf[off + 2];
            maxp = le16(g_cfg_buf + off + 4) & 0x7FF;
            interval = g_cfg_buf[off + 6];
            break;
        }
        off += blen;
    }

    h->is_hub = true;
    h->hub_ss = h->speed >= 4;
    if (!usb_set_config(h, g_cfg_buf[5])) {
        usb_log("hub: set configuration failed");
        return;
    }
    if (h->hub_ss && !usb_control(h, 0x20, 12, h->depth, 0, NULL, 0, false))
        usb_log("hub: SET_HUB_DEPTH failed");

    uint8_t hd[16];
    memset(hd, 0, sizeof hd);
    if (!usb_control(h, 0xA0, 6, (uint16_t)((h->hub_ss ? 0x2A : 0x29) << 8), 0, hd, sizeof hd, true)) {
        usb_log("hub: descriptor read failed");
        return;
    }
    uint32_t nports = hd[2];
    if (nports > 15) nports = 15;              /* the route string's limit */
    uint16_t chars = (uint16_t)(hd[3] | hd[4] << 8);
    uint32_t pgood = (uint32_t)hd[5] * 2u;
    h->hub_nports = (uint8_t)nports;
    h->hub_ttt = h->speed == 3 ? (uint8_t)((chars >> 5) & 3) : 0;

    /* the controller learns it is a hub (slot context), with the status
       endpoint when there is one; else by itself and the ports polled */
    if (ep_addr && maxp) {
        void *buf = usb_pages(1, &h->hub_buf_phys);
        void *ring = usb_pages(1, &h->hub_ring.phys);
        if (buf && ring) {
            h->hub_buf = (uint8_t *)buf;
            h->hub_ring.trb = (UsbTrb *)ring;
            usb_ring_init(&h->hub_ring, h->hub_ring.phys);
            uint8_t id = (uint8_t)(((ep_addr & 0x0F) << 1) | 1u);
            if (maxp > 4) maxp = 4;
            if (usb_configure_ep(h, id, 7, maxp, xhci_interval(h->speed, interval), &h->hub_ring)) {
                h->hub_ep = id;
                h->hub_maxp = maxp;
            }
        }
    }
    if (!h->hub_ep) {
        uint32_t cs = h->hc->ctx_stride;
        memset(h->in, 0, PAGE_SIZE);
        ((uint32_t *)h->in)[1] = 1u;            /* the slot only */
        fill_slot(h, h->in + cs, h->max_ep);
        __sync_synchronize();
        if (usb_cmd(h->hc, 12, h->slot, h->in_phys, NULL) != 1)
            usb_log("hub: the controller was not told it is a hub");
    }

    UsbLine l = { .n = 0 };
    ul_s(&l, "hub "); ul_x(&l, h->vid, 4); ul_s(&l, ":"); ul_x(&l, h->pid, 4);
    ul_s(&l, ", "); ul_s(&l, speed_name(h->speed)); ul_s(&l, " speed, ");
    ul_d(&l, nports); ul_s(&l, " ports, depth "); ul_d(&l, h->depth);
    ul_s(&l, h->hub_ep ? ", status endpoint" : ", polled");
    ul_end(&l);

    for (uint32_t p = 1; p <= nports; p++)
        usb_control(h, 0x23, 3, HUB_PORT_POWER, (uint16_t)p, NULL, 0, false);
    /* power good, then the devices' connect debounce (USB 2.0 7.1.7.3) */
    usb_delay_ms((pgood < 20 ? 20 : pgood) + 100);

    if (h->hub_ep) hub_submit(h);               /* no change missed while probing */
    for (uint32_t p = 1; p <= nports && h->used; p++)
        hub_port_check(h, p, true);
}

/* ------------------------------------------------------------------ */
/* enumeration                                                         */

/* A device after its port's reset: a slot, an address, its descriptors,
   its configuration, then whatever it is (hub, HID, network, storage).
   false: worth another try. */
static bool enumerate(UsbHc *hc, UsbDev *parent, uint32_t port, int speed)
{
    if (parent && parent->depth + 1u > USB_MAX_DEPTH) {
        usb_log("hub: too deep, device left alone");
        return true;
    }
    uint32_t slot = 0;
    uint32_t st = usb_cmd(hc, 9, 0, 0, &slot);
    if (st != 1 || slot == 0 || slot >= USB_MAX_SLOTS) {
        usb_log_hex("enable slot failed, status=", st);
        return true;
    }

    UsbDev *d = dev_alloc(hc, (uint8_t)slot);
    if (!d) {
        usb_cmd(hc, 10, slot, 0, NULL);
        usb_log("too many USB devices");
        return true;
    }
    d->speed = (uint8_t)speed;
    d->max_ep = 1;
    d->ep0_maxp = (speed == 2) ? 8 : ((speed >= 4) ? 512 : 64);
    if (parent) {
        d->parent = parent;
        d->port = parent->port;
        d->hub_port = (uint8_t)port;
        d->depth = (uint8_t)(parent->depth + 1u);
        d->route = parent->route | ((uint32_t)(port > 15 ? 15 : port) << (4 * parent->depth));
        if (speed <= 2 && parent->speed == 3) {  /* LS/FS behind a high-speed hub: its TT */
            d->tt_slot = parent->slot;
            d->tt_port = (uint8_t)port;
        } else {
            d->tt_slot = parent->tt_slot;
            d->tt_port = parent->tt_port;
        }
    } else {
        d->port = (uint8_t)port;
    }

    d->ctx = usb_pages(1, &d->ctx_phys);
    d->in  = usb_pages(1, &d->in_phys);
    void *ring = usb_pages(1, &d->ep0.phys);
    if (!d->ctx || !d->in || !ring) {
        drop_dev(d);
        return true;
    }
    d->ep0.trb = (UsbTrb *)ring;
    usb_ring_init(&d->ep0, d->ep0.phys);

    if (!address_device(d)) {
        usb_log_hex("address device failed, code=", hc->cmd_code);
        drop_dev(d);
        return false;
    }

    /* ep0's packet size was a guess from the speed: a full-speed device
       may use 8, 16, 32 or 64. Its first 8 descriptor bytes say
       (bMaxPacketSize0; SuperSpeed: 2^n), and Evaluate Context fixes the
       endpoint context when the guess was wrong. */
    uint8_t desc[18];
    if (usb_get_desc(d, 1, 0, desc, 8)) {
        uint16_t mps = (speed >= 4) ? (uint16_t)(1u << (desc[7] & 0xF)) : desc[7];
        if (mps >= 8 && mps != d->ep0_maxp) {
            d->ep0_maxp = mps;
            uint32_t *icc = (uint32_t *)d->in;
            icc[0] = 0;
            icc[1] = 2u;                            /* EP0 only */
            uint8_t *ep0 = d->in + 2u * hc->ctx_stride;
            *(uint32_t *)(ep0 + 4) = ((uint32_t)mps << 16) | (4u << 3) | (3u << 1);
            __sync_synchronize();
            if (usb_cmd(hc, 13, d->slot, d->in_phys, NULL) != 1)
                usb_log_hex("evaluate context (ep0 size) failed, size=", mps);
        }
    }
    if (!usb_get_desc(d, 1, 0, desc, sizeof(desc))) {
        usb_log("device descriptor read failed");
        drop_dev(d);
        return false;
    }
    d->vid = le16(desc + 8);
    d->pid = le16(desc + 10);

    uint16_t total = 0;
    if (!usb_get_desc(d, 2, 0, g_cfg_buf, 512)) {
        usb_log("configuration descriptor read failed");
        drop_dev(d);
        return false;
    }
    total = le16(g_cfg_buf + 2);
    if (total < 9 || total > 512) total = 512;
    /* a device with more configurations (a phone, a modem: one is often
       vendor-only): the second, when only it has something we drive */
    if (desc[17] > 1 && !cfg_known(total) && usb_get_desc(d, 2, 1, g_cfg_buf, 512)) {
        uint16_t t2 = le16(g_cfg_buf + 2);
        if (t2 >= 9 && t2 <= 512 && cfg_known(t2)) total = t2;
        else if (usb_get_desc(d, 2, 0, g_cfg_buf, 512)) total = le16(g_cfg_buf + 2) > 512 ? 512 : le16(g_cfg_buf + 2);
    }

    {
        UsbLine l = { .n = 0 };
        ul_where(&l, hc, parent, port);
        ul_s(&l, ": "); ul_x(&l, d->vid, 4); ul_s(&l, ":"); ul_x(&l, d->pid, 4);
        ul_s(&l, ", "); ul_s(&l, speed_name(speed)); ul_s(&l, " speed, slot "); ul_d(&l, slot);
        ul_s(&l, ", class "); ul_x(&l, desc[4], 2);
        ul_end(&l);
    }

    if (desc[4] == 9 || cfg_has_class(total, 9)) {
        if (g_usb_one) {
            usb_log("hub left alone (boot.cfg usb=one)");
            return true;
        }
        hub_setup(d);
        return true;
    }

    uint8_t cfg_value = g_cfg_buf[5];
    if (!usb_set_config(d, cfg_value)) {
        usb_log("set configuration failed");
        drop_dev(d);
        return false;
    }

    /* One HID interface is driven: a device with several (a gaming mouse
       is "mouse + keyboard" in one) gives its mouse, else its keyboard,
       else its first -- each endpoint with ITS interface's number and
       protocol (they used to be the last interface's: the mouse's
       endpoint went to the keyboard's interface). */
    uint8_t iface = 0, cls = 0, sub = 0, proto = 0, alt = 0;
    UsbNetInfo ni;
    memset(&ni, 0, sizeof ni);
    uint8_t hid_ep = 0, st_in = 0, st_out = 0, hid_iface = 0, hid_proto = 0;
    uint16_t hid_maxp = 0, st_maxp_in = 0, st_maxp_out = 0;
    uint8_t hid_interval = 0;
    int hid_rank = 0;                     /* 3 mouse, 2 keyboard, 1 other HID */

    for (uint32_t off = 0; off + 2 <= total; ) {
        uint8_t blen = g_cfg_buf[off];
        uint8_t btype = g_cfg_buf[off + 1];
        if (blen < 2) break;

        if (btype == 4 && blen >= 9) {
            iface = g_cfg_buf[off + 2];
            alt = g_cfg_buf[off + 3];
            cls = g_cfg_buf[off + 5];
            sub = g_cfg_buf[off + 6];
            proto = g_cfg_buf[off + 7];
            /* the network's control interface: RNDIS (Android's tethering
               is "wireless controller"; Windows-style is CDC, vendor
               protocol), or CDC ECM */
            if (!ni.kind && ((cls == 0xE0 && sub == 1 && proto == 3) || (cls == 2 && sub == 2 && proto == 0xFF))) {
                ni.kind = 1; ni.comm_iface = iface;
            } else if (!ni.kind && cls == 2 && sub == 6) {
                ni.kind = 2; ni.comm_iface = iface;
            }
        } else if (btype == 0x24 && blen >= 4 && g_cfg_buf[off + 2] == 0x0F) {
            ni.mac_str = g_cfg_buf[off + 3];      /* CDC Ethernet: iMACAddress */
        } else if (btype == 5 && blen >= 7) {
            uint8_t addr = g_cfg_buf[off + 2];
            uint8_t attr = g_cfg_buf[off + 3] & 0x3;
            uint16_t maxp = le16(g_cfg_buf + off + 4);
            uint8_t interval = g_cfg_buf[off + 6];

            if (cls == 3 && attr == 3 && (addr & 0x80)) {
                int rank = proto == 2 ? 3 : proto == 1 ? 2 : 1;
                if (rank > hid_rank) {
                    hid_rank = rank;
                    hid_ep = addr;
                    hid_maxp = maxp;
                    hid_interval = interval;
                    hid_iface = iface;
                    hid_proto = proto;
                }
            } else if (cls == 0x0A && attr == 2 && ni.kind) {
                ni.data_iface = iface;
                ni.data_alt = alt;
                if (addr & 0x80) { ni.in_addr = addr; ni.in_maxp = maxp; }
                else { ni.out_addr = addr; ni.out_maxp = maxp; }
            } else if (cls == 8 && attr == 2) {
                if (addr & 0x80) {
                    st_in = addr;
                    st_maxp_in = maxp;
                } else {
                    st_out = addr;
                    st_maxp_out = maxp;
                }
            }
        }
        off += blen;
    }

    if (!hid_ep && !st_in && !ni.in_addr) {
        usb_log_hex("no HID/storage interface; config bytes=", total);
        usb_log_hex("  first interface class=", g_cfg_buf[9 + 5]);
    }

    /* a HID interface that is neither a keyboard nor a mouse (a DAC's
       volume keys, a gamepad, a UPS): its reports are no key presses --
       read as a keyboard's they typed garbage */
    if (hid_ep && hid_proto != 1 && hid_proto != 2) {
        usb_log_hex("HID, not a keyboard/mouse (left alone), interface=", hid_iface);
        hid_ep = 0;
    }
    if (hid_ep && hid_maxp) {
        usb_log_hex("HID interface=", hid_iface);
        usb_log_hex("HID protocol=", hid_proto);
        usb_log_hex("HID maxp=", hid_maxp);
        if (usb_hid_setup(d, hid_iface, hid_proto, hid_ep, hid_maxp, hid_interval))
            usb_log(hid_proto == 2 ? "HID mouse ready" : "HID keyboard ready");
        else
            usb_log("HID setup failed");
    }

    if (ni.kind && ni.in_addr && ni.out_addr && ni.in_maxp) {
        if (!usb_net_setup(d, &ni)) usb_log("network device setup failed");
    }

    if (st_in && st_out && st_maxp_in) {
        if (usb_storage_setup(d, st_in, st_out, st_maxp_in, st_maxp_out))
            usb_log("mass storage ready");
        else
            usb_log("mass storage setup failed");
    }
    return true;
}

/* Hotplug: a root port whose connection changed (CSC) gets a device
   probed on it, or the device that was there let go (Disable Slot); a
   hub's ports the same, from its status-change reports. The boot stick
   in use is never let go: the system may be reading it. */
static void port_scan(void)
{
    static uint32_t round;
    round++;
    for (uint32_t h = 0; h < g_nhcs; h++) {
        UsbHc *hc = &g_hcs[h];
        if (!hc->up) continue;
        for (uint32_t port = 1; port <= hc->max_ports && port <= USB_MAX_PORTS; port++) {
            volatile uint8_t *p = portsc(hc, port);
            uint32_t v = R32(p);
            if (!(v & PORTSC_CSC)) continue;
            UsbDev *d = dev_at(hc, NULL, port);
            /* what was there is gone -- or was replaced between two looks: a
               phone switching USB mode (file transfer -> tethering) drops off
               and comes back as another device within a few ms, and taking
               it for the old one left it never configured (the phone then
               falls back to "charging only") */
            /* still enabled: the device never left (a connect-change with no
               disconnect, seen on real machines): nothing to do. Disabled:
               it went away, or went and came back. */
            if (d && (v & PORTSC_CCS) && (v & PORTSC_PED)) {
                W32(p, (v & ~(PORTSC_PED | PORTSC_CHG)) | PORTSC_CSC);
                continue;
            }
            W32(p, (v & ~(PORTSC_PED | PORTSC_CHG)) | PORTSC_CSC);
            if (d && !tree_has_storage(d)) {
                UsbLine l = { .n = 0 };
                ul_s(&l, (v & PORTSC_CCS) ? "device replaced: " : "device pulled out: ");
                ul_where(&l, hc, NULL, port);
                ul_end(&l);
                drop_tree(d);
                d = NULL;
            }
            if ((v & PORTSC_CCS) && !d) {
                UsbLine l = { .n = 0 };
                ul_s(&l, "device plugged in: ");
                ul_where(&l, hc, NULL, port);
                ul_end(&l);
                /* USB 2.0 7.1.7.3: 100 ms for the contacts to settle before
                   the reset -- resetting at once failed a phone's addressing */
                sched_sleep_ms(150);
                if (!(R32(p) & PORTSC_CCS)) continue;
                probe_root(hc, port);
            }
        }
    }

    /* the hubs: the ports their reports named; a hub without a working
       status endpoint has all its ports asked, twice a second or so */
    for (uint32_t i = 0; i < USB_MAX_DEVS; i++) {
        UsbDev *hub = &g_usb_devs[i];
        if (!hub->used || !hub->is_hub || !hub->hub_nports) continue;
        if (hub->hub_ep) {
            if (!hub->hub_pending) continue;
            uint64_t fl = spin_lock_irqsave(&g_usb_lock);   /* (hub_event() adds to them) */
            uint32_t bits = hub->hub_bits;
            hub->hub_bits = 0;
            spin_unlock_irqrestore(&g_usb_lock, fl);
            for (uint32_t p = 1; p <= hub->hub_nports && hub->used; p++)
                if (bits & (1u << p)) hub_port_check(hub, p, false);
            if (hub->used && hub->hub_ep) hub_submit(hub);
        } else if (round % 4 == 0 || hub->hub_pending) {
            hub->hub_pending = false;
            for (uint32_t p = 1; p <= hub->hub_nports && hub->used; p++)
                hub_port_check(hub, p, false);
        }
    }
}

/* ------------------------------------------------------------------ */
/* controllers                                                         */

/* xHCI extended capabilities: 1 -- firmware may still own the controller
   for pre-boot USB keyboard/mouse emulation (UEFI uses this too); 2 --
   which root ports are USB 2 and which USB 3. */
static void hc_ext_caps(UsbHc *hc, uint32_t hcc1)
{
    uint32_t off = (hcc1 >> 16) & 0xFFFFu;

    for (int guard = 0; off && guard < 64; guard++) {
        volatile uint32_t *cap = (volatile uint32_t *)(hc->mmio + off * 4u);
        uint32_t v = *cap;
        uint32_t id = v & 0xFFu;
        uint32_t next = (v >> 8) & 0xFFu;

        if (id == 1) {
            uint32_t s = *cap;
            *cap = s | (1u << 24);              /* HC OS Owned */
            bool ok = false;
            for (int i = 0; i < 1000; i++) {
                if (!(*cap & (1u << 16))) {     /* BIOS Owned clear */
                    ok = true;
                    break;
                }
                usb_delay_ms(1);
            }
            cap[1] = 0;                         /* disable legacy SMIs */
            UsbLine l = { .n = 0 };
            ul_s(&l, "xHCI #"); ul_d(&l, (uint64_t)hc->idx);
            ul_s(&l, ok ? ": legacy handoff OK" : ": legacy handoff timeout");
            ul_end(&l);
        } else if (id == 2) {
            uint32_t major = v >> 24;
            uint32_t first = cap[2] & 0xFFu, count = (cap[2] >> 8) & 0xFFu;
            for (uint32_t p = first; p && p < first + count && p <= USB_MAX_PORTS; p++)
                hc->port_major[p] = (uint8_t)major;
        }
        if (!next) break;
        off += next;
    }
}

/* the size of a memory BAR, by the usual sizing write (decoding off meanwhile) */
static uint64_t bar_size(uint8_t b, uint8_t s, uint8_t f, bool is64)
{
    uint32_t cmd = pci_read_config(b, s, f, 0x04);
    pci_write_config(b, s, f, 0x04, cmd & ~0x2u);
    uint32_t lo = pci_read_config(b, s, f, 0x10);
    pci_write_config(b, s, f, 0x10, 0xFFFFFFFFu);
    uint32_t szlo = pci_read_config(b, s, f, 0x10);
    pci_write_config(b, s, f, 0x10, lo);
    uint32_t szhi = 0xFFFFFFFFu;
    if (is64) {
        uint32_t hi = pci_read_config(b, s, f, 0x14);
        pci_write_config(b, s, f, 0x14, 0xFFFFFFFFu);
        szhi = pci_read_config(b, s, f, 0x14);
        pci_write_config(b, s, f, 0x14, hi);
    }
    pci_write_config(b, s, f, 0x04, cmd);
    uint64_t mask = ((uint64_t)szhi << 32) | (szlo & ~0xFull);
    if (!(szlo & ~0xFull)) return 0;
    return ~mask + 1;
}

static bool hc_wait(UsbHc *hc, uint32_t reg, uint32_t mask, uint32_t want, uint64_t cycles)
{
    uint64_t start = usb_tsc();
    while ((R32(hc->op + reg) & mask) != want) {
        if (usb_past(start, cycles)) return false;
        usb_spin();
    }
    return true;
}

static void hc_say(UsbHc *hc, const char *s)
{
    UsbLine l = { .n = 0 };
    ul_s(&l, "xHCI #"); ul_d(&l, (uint64_t)hc->idx); ul_s(&l, ": "); ul_s(&l, s);
    ul_end(&l);
}

/* one controller: mapped, taken from the firmware, reset, its rings set
   up, running. Its ports are probed later, all controllers' together. */
static bool hc_init(UsbHc *hc)
{
    uint8_t b = hc->bus, s = hc->dev, f = hc->func;
    uint32_t bar0 = pci_read_config(b, s, f, 0x10);
    bool is64 = (bar0 & 0x6u) == 0x4u;
    uint64_t mmio = bar0 & ~0xFULL;
    if (is64) mmio |= (uint64_t)pci_read_config(b, s, f, 0x14) << 32;
    if (!mmio || (bar0 & 1u)) {
        hc_say(hc, "BAR0 is not a memory BAR");
        return false;
    }
    uint64_t size = bar_size(b, s, f, is64);
    if (size < 0x10000) size = 0x10000;
    if (size > 0x400000) size = 0x400000;

    uint32_t pcicmd = pci_read_config(b, s, f, 0x04);
    pci_write_config(b, s, f, 0x04, pcicmd | 0x6u);   /* memory + bus master */

    hc->mmio = (volatile uint8_t *)vmm_map_mmio(mmio, size);
    if (!hc->mmio) {
        hc_say(hc, "failed to map registers");
        return false;
    }

    uint32_t caplen = *(volatile uint8_t *)hc->mmio;
    uint32_t hciver = R32(hc->mmio) >> 16;
    uint32_t hcs1 = R32(hc->mmio + 0x04);
    uint32_t hcs2 = R32(hc->mmio + 0x08);
    uint32_t hcc1 = R32(hc->mmio + 0x10);
    uint32_t dboff = R32(hc->mmio + 0x14) & ~3u;
    uint32_t rtsoff = R32(hc->mmio + 0x18) & ~0x1Fu;
    if (hcs1 == 0xFFFFFFFFu) {
        hc_say(hc, "registers read all ones (powered off?)");
        return false;
    }

    hc->op = hc->mmio + caplen;
    hc->rt = hc->mmio + rtsoff;
    hc->db = hc->mmio + dboff;
    hc->ctx_stride = (hcc1 & 4u) ? 64u : 32u;
    hc->ac64 = (hcc1 & 1u) != 0;
    if (!hc->ac64) g_usb_ac64 = false;
    hc->max_ports = (hcs1 >> 24) & 0xFFu;
    hc->max_slots = hcs1 & 0xFFu;
    if (hc->max_slots >= USB_MAX_SLOTS) hc->max_slots = USB_MAX_SLOTS - 1;
    if (hc->max_slots == 0) hc->max_slots = 1;
    uint32_t nsp = (((hcs2 >> 21) & 0x1Fu) << 5) | ((hcs2 >> 27) & 0x1Fu);

    {
        UsbLine l = { .n = 0 };
        ul_s(&l, "xHCI #"); ul_d(&l, (uint64_t)hc->idx); ul_s(&l, " at ");
        ul_x(&l, b, 2); ul_s(&l, ":"); ul_x(&l, s, 2); ul_s(&l, "."); ul_d(&l, f);
        ul_s(&l, " "); ul_x(&l, hc->vendor, 4); ul_s(&l, ":"); ul_x(&l, hc->device, 4);
        ul_s(&l, " v"); ul_x(&l, hciver, 4);
        ul_s(&l, ", ports "); ul_d(&l, hc->max_ports);
        ul_s(&l, ", slots "); ul_d(&l, hcs1 & 0xFFu);
        ul_s(&l, ", ctx "); ul_d(&l, hc->ctx_stride);
        ul_s(&l, hc->ac64 ? ", 64-bit" : ", 32-bit");
        ul_s(&l, ", scratchpad "); ul_d(&l, nsp);
        ul_s(&l, ", BAR "); ul_x(&l, mmio, 10); ul_s(&l, "+"); ul_x(&l, size, 6);
        ul_end(&l);
    }
    if ((uint64_t)dboff + 4u * 256u > size || (uint64_t)rtsoff + 0x40u > size)
        hc_say(hc, "WARNING: doorbells/runtime registers beyond the mapping");

    hc_ext_caps(hc, hcc1);
    {
        UsbLine l = { .n = 0 };
        ul_s(&l, "xHCI #"); ul_d(&l, (uint64_t)hc->idx); ul_s(&l, " port types:");
        for (uint32_t p = 1; p <= hc->max_ports && p <= USB_MAX_PORTS; p++) {
            ul_s(&l, " "); ul_d(&l, hc->port_major[p]);
        }
        ul_end(&l);
    }

    uint64_t cmd_phys = 0, ev_phys = 0, erst_phys = 0, dcbaa_phys = 0;
    void *cmd = usb_pages(1, &cmd_phys);
    void *ev  = usb_pages(1, &ev_phys);
    void *er  = usb_pages(1, &erst_phys);
    void *dc  = usb_pages(1, &dcbaa_phys);
    if (!cmd || !ev || !er || !dc) {
        hc_say(hc, "out of memory for its structures");
        return false;
    }
    hc->cmd_ring.trb = (UsbTrb *)cmd;
    usb_ring_init(&hc->cmd_ring, cmd_phys);
    hc->ev_ring.trb = (UsbTrb *)ev;
    hc->ev_ring.phys = ev_phys;
    hc->ev_ring.enq = 0;
    hc->ev_ring.ccs = 1;
    hc->dcbaa = (uint64_t *)dc;
    hc->erst_phys = erst_phys;

    /* Scratchpad: pages the controller keeps its own state in, handed over
       through DCBAA[0]. QEMU asks for none; a real Intel xHCI won't address
       a device without them. */
    if (nsp) {
        uint64_t arr_phys = 0;
        uint64_t *arr = usb_pages(1, &arr_phys);
        if (!arr || nsp > 512) {
            hc_say(hc, "out of memory for the scratchpad");
            return false;
        }
        for (uint32_t i = 0; i < nsp; i++) {
            uint64_t page = 0;
            if (!usb_pages(1, &page)) {
                hc_say(hc, "out of memory for the scratchpad");
                return false;
            }
            arr[i] = page;
        }
        hc->dcbaa[0] = arr_phys;
    }

    /* Event Ring Segment Table: one segment of USB_TRBS TRBs. */
    *(uint64_t *)((uint8_t *)er + 0) = ev_phys;
    *(uint32_t *)((uint8_t *)er + 8) = USB_TRBS;

    if (!hc_wait(hc, 0x04, USBSTS_CNR, 0, 10000000000ULL)) {
        hc_say(hc, "controller not ready");
        return false;
    }
    /* still running (the firmware's, with a USB keyboard in its setup):
       stopped first -- a reset of a running controller is undefined */
    if (!(R32(hc->op + 0x04) & USBSTS_HCH)) {
        hc_say(hc, "was running (firmware): stopping it");
        W32(hc->op + 0x00, R32(hc->op + 0x00) & ~USBCMD_RUN);
        if (!hc_wait(hc, 0x04, USBSTS_HCH, USBSTS_HCH, 1000000000ULL))
            hc_say(hc, "did not halt");
    }

    W32(hc->op + 0x00, USBCMD_HCRST);
    if (!hc_wait(hc, 0x00, USBCMD_HCRST, 0, 10000000000ULL) ||
        !hc_wait(hc, 0x04, USBSTS_CNR, 0, 10000000000ULL)) {
        hc_say(hc, "controller reset timed out");
        return false;
    }

    W32(hc->op + 0x08, 1);                      /* 4 KB page size */
    W32(hc->op + 0x30, (uint32_t)dcbaa_phys);
    W32(hc->op + 0x34, (uint32_t)(dcbaa_phys >> 32));
    W32(hc->op + 0x38, hc->max_slots);
    W32(hc->op + 0x18, (uint32_t)(cmd_phys | 1u));
    W32(hc->op + 0x1C, (uint32_t)(cmd_phys >> 32));

    W32(hc->rt + 0x20, 0);                      /* IMAN: no interrupts */
    W32(hc->rt + 0x24, 0);                      /* IMOD */
    W32(hc->rt + 0x28, 1);                      /* ERSTSZ */
    W32(hc->rt + 0x30, (uint32_t)erst_phys);
    W32(hc->rt + 0x34, (uint32_t)(erst_phys >> 32));
    W32(hc->rt + 0x38, (uint32_t)ev_phys | 8u); /* ERDP, EHB */
    W32(hc->rt + 0x3C, (uint32_t)(ev_phys >> 32));

    __sync_synchronize();
    W32(hc->op + 0x00, USBCMD_RUN);

    if (!hc_wait(hc, 0x04, USBSTS_HCH, 0, 3000000000ULL)) {
        hc_say(hc, "controller did not start");
        return false;
    }
    hc->up = true;
    return true;
}

/* every port of a controller, as it is after the reset: PORTSC raw */
static void hc_log_ports(UsbHc *hc)
{
    UsbLine l = { .n = 0 };
    ul_s(&l, "xHCI #"); ul_d(&l, (uint64_t)hc->idx); ul_s(&l, " PORTSC:");
    uint32_t shown = 0;
    for (uint32_t port = 1; port <= hc->max_ports && port <= USB_MAX_PORTS; port++) {
        uint32_t v = R32(portsc(hc, port));
        if (l.n > 200) { ul_end(&l); ul_s(&l, "  "); }
        ul_s(&l, " "); ul_d(&l, port); ul_s(&l, "="); ul_x(&l, v, 8);
        if (v & PORTSC_CCS) shown++;
    }
    ul_end(&l);
    ul_s(&l, "xHCI #"); ul_d(&l, (uint64_t)hc->idx); ul_s(&l, ": ");
    ul_d(&l, shown); ul_s(&l, " connected");
    for (uint32_t port = 1; port <= hc->max_ports && port <= USB_MAX_PORTS; port++) {
        uint32_t v = R32(portsc(hc, port));
        if (!(v & PORTSC_CCS)) continue;
        ul_s(&l, ", port "); ul_d(&l, port); ul_s(&l, " ");
        ul_s(&l, speed_name((int)((v >> 10) & 0xF)));
    }
    ul_end(&l);
}

/* a line of boot.cfg, exactly */
static bool cfg_line(const char *cfg, const char *line)
{
    for (int i = 0; cfg[i]; i++) {
        if (i && cfg[i - 1] != '\n') continue;
        int k = 0;
        while (line[k] && cfg[i + k] == line[k]) k++;
        if (!line[k] && (cfg[i + k] == '\n' || cfg[i + k] == '\r' || !cfg[i + k])) return true;
    }
    return false;
}

void usb_init(void)
{
    spin_init(&g_usb_lock, "usb");
    {
        char cfg[512] = { 0 };
        VfsFile *cf = vfs_open("/etc/wynland/boot.cfg");
        if (cf) { vfs_read(cf, cfg, sizeof cfg - 1); vfs_close(cf); }
        g_usb_one = cfg_line(cfg, "usb=one");
        if (g_usb_one) usb_log("boot.cfg usb=one: the first controller only, no hubs");
    }

    /* every xHCI controller (class 0C, subclass 03, prog-if 30) */
    uint32_t want = g_usb_one ? 1u : USB_MAX_HCS;
    for (uint32_t bus = 0; bus < 256 && g_nhcs < want; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint8_t nfunc = 1;
            for (uint8_t func = 0; func < nfunc; func++) {
                uint32_t reg0 = pci_read_config((uint8_t)bus, slot, func, 0x00);
                if ((reg0 & 0xFFFF) == 0xFFFF) continue;
                if (func == 0 && (pci_read_config((uint8_t)bus, slot, 0, 0x0C) >> 16) & 0x80)
                    nfunc = 8;                  /* multi-function device */
                uint32_t reg8 = pci_read_config((uint8_t)bus, slot, func, 0x08);
                if ((reg8 >> 8) != 0x0C0330u) continue;
                if (g_nhcs >= want) break;
                UsbHc *hc = &g_hcs[g_nhcs];
                memset(hc, 0, sizeof *hc);
                hc->idx = (int)g_nhcs;
                hc->bus = (uint8_t)bus;
                hc->dev = slot;
                hc->func = func;
                hc->vendor = (uint16_t)reg0;
                hc->device = (uint16_t)(reg0 >> 16);
                g_nhcs++;
            }
        }
    }
    if (!g_nhcs) {
        usb_log("no xHCI controller");
        return;
    }
    usb_log_hex("xHCI controllers found: ", g_nhcs);

    g_cfg_buf = usb_pages(1, &g_cfg_buf_phys);
    g_ctl_buf = usb_pages(1, &g_ctl_buf_phys);
    if (!g_cfg_buf || !g_ctl_buf) {
        usb_log("out of memory for xHCI buffers");
        return;
    }

    uint32_t running = 0;
    for (uint32_t i = 0; i < g_nhcs; i++)
        if (hc_init(&g_hcs[i])) running++;
    if (!running) {
        usb_log("no xHCI controller started");
        return;
    }

    /* After the reset every device re-attaches on its own time: USB 2
       debounces for 100 ms, USB 3 trains its link. QEMU's are there at
       once; a real machine's are not -- probing right away found none.
       One wait for all the controllers. */
    usb_delay_ms(300);
    for (uint32_t i = 0; i < g_nhcs; i++) {
        UsbHc *hc = &g_hcs[i];
        if (!hc->up) continue;
        hc_log_ports(hc);
        for (uint32_t port = 1; port <= hc->max_ports && port <= USB_MAX_PORTS; port++)
            probe_root(hc, port);
    }

    g_up = true;
    usb_log_hex("xHCI ready (polled), controllers running: ", running);
    g_usb_may_sleep = true;
    thread_create(usb_poll_thread, NULL);
}

bool usb_ready(void)
{
    return g_up;
}
