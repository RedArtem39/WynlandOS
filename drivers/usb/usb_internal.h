/*
 * WynlandOS - xHCI internals shared by the USB driver files
 */
#pragma once

#include <wynland/types.h>
#include <wynland/usb.h>
#include <wynland/spinlock.h>

#define USB_TRBS        256u
#define USB_MAX_HCS     8u      /* xHCI controllers (a Ryzen desktop has 3-5) */
#define USB_MAX_SLOTS   32u     /* per controller; slot ids 1..31 */
#define USB_MAX_DEVS    32u     /* all controllers, hubs included */
#define USB_MAX_PORTS   32u     /* root ports per controller looked at */
#define USB_MAX_DEPTH   5u      /* hubs below the root (USB 2.0 11.1.2.1) */

typedef struct {
    uint64_t param;
    uint32_t status;
    uint32_t control;
} UsbTrb;

typedef struct {
    UsbTrb  *trb;
    uint64_t phys;
    uint32_t enq;
    uint8_t  ccs;
} UsbRing;

/* one xHCI controller */
typedef struct UsbHc {
    int      idx;
    uint8_t  bus, dev, func;
    uint16_t vendor, device;
    volatile uint8_t *mmio, *op, *rt, *db;
    uint32_t ctx_stride;                     /* 32 or 64 bytes        */
    bool     ac64;
    uint32_t max_ports, max_slots;
    UsbRing  cmd_ring;
    UsbRing  ev_ring;
    uint64_t *dcbaa;
    uint64_t erst_phys;
    volatile bool     cmd_done;
    volatile uint8_t  cmd_slot;
    volatile uint32_t cmd_code;
    uint8_t  port_major[USB_MAX_PORTS + 1];  /* 2 or 3 (Supported Protocol), 0: unknown */
    bool     up;
} UsbHc;

typedef struct UsbDev {
    bool     used;
    UsbHc   *hc;
    uint8_t  slot, port, speed;              /* port: the ROOT port it is under */
    uint8_t  max_ep;                         /* the highest endpoint id configured */
    uint16_t ep0_maxp;
    uint16_t vid, pid;

    /* where it sits: on a root port (parent NULL) or a hub's port */
    struct UsbDev *parent;
    uint8_t  hub_port;                       /* its port on the parent hub */
    uint8_t  depth;                          /* hubs above it */
    uint32_t route;                          /* xHCI route string */
    uint8_t  tt_slot, tt_port;               /* LS/FS behind a HS hub: its transaction translator */

    /* a hub */
    bool     is_hub, hub_ss;
    uint8_t  hub_nports, hub_ttt;
    uint8_t  hub_ep;                         /* its status-change endpoint id, 0: polled */
    uint16_t hub_maxp;
    UsbRing  hub_ring;
    uint8_t *hub_buf;   uint64_t hub_buf_phys;
    volatile uint32_t hub_bits;              /* ports that changed (bit n: port n) */
    volatile bool hub_pending;               /* hub_bits filled, transfer not resubmitted */

    UsbRing  ep0;
    uint8_t *ctx;       uint64_t ctx_phys;   /* device context       */
    uint8_t *in;        uint64_t in_phys;    /* input context        */

    /* HID */
    int      hid_kind;                       /* 1 keyboard, 2 mouse   */
    uint8_t  hid_ep;                         /* endpoint id           */
    uint16_t hid_maxp;
    UsbRing  hid_ring;
    uint8_t *hid_buf;   uint64_t hid_buf_phys;
    uint8_t  hid_prev[8];
    uint8_t  hid_buttons;
    bool     hid_started;
    /* a mouse in report protocol: where its report descriptor puts the
       fields (bit offsets after the report ID; size 0: absent) */
    bool     hid_parsed;
    uint8_t  hid_iface;                      /* its interface (SET_PROTOCOL) */
    uint16_t hid_dead;                       /* report protocol: reports in a row that said nothing */
    volatile bool hid_to_boot;               /* back to the boot protocol (the poll thread does it) */
    uint8_t  hid_rid;                        /* its report ID, 0: none */
    uint16_t hid_bo, hid_bn;                 /* buttons: first bit, how many */
    uint16_t hid_xo, hid_yo, hid_wo;         /* X, Y, the wheel */
    uint8_t  hid_xs, hid_ys, hid_ws;

    /* Mass storage (BOT) */
    bool     storage;
    uint8_t  st_in, st_out;                  /* endpoint ids          */
    uint16_t st_maxp_in, st_maxp_out;
    UsbRing  st_ring_in, st_ring_out;
} UsbDev;

extern UsbDev  g_usb_devs[USB_MAX_DEVS];
extern Spinlock g_usb_lock;
extern UsbDev *g_usb_storage;

/* ---- xhci.c ------------------------------------------------------- */
void *usb_pages(uint32_t count, uint64_t *phys);
void usb_log(const char *s);
void usb_log_hex(const char *s, uint64_t v);
void usb_poll_thread(void *arg);
void usb_drain(void);

void usb_ring_init(UsbRing *r, uint64_t phys);
void usb_ring_push(UsbRing *r, uint64_t param, uint32_t status, uint32_t control);
void usb_db(UsbDev *d, uint32_t target);
void usb_enqueue(UsbDev *d, UsbRing *r, uint64_t param, uint32_t status, uint32_t control,
                 uint32_t target);

uint32_t usb_cmd(UsbHc *hc, uint32_t type, uint32_t slot, uint64_t ptr, uint32_t *out_slot);
bool usb_control(UsbDev *d, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                 void *buf, uint16_t len, bool in);
bool usb_get_desc(UsbDev *d, uint8_t type, uint8_t index, void *buf, uint16_t len);
bool usb_set_config(UsbDev *d, uint8_t value);
bool usb_set_protocol(UsbDev *d, uint8_t iface, uint8_t proto);
bool usb_configure_ep(UsbDev *d, uint8_t ep_id, uint8_t type, uint16_t maxp,
                      uint8_t interval, UsbRing *ring);
bool usb_bulk_xfer(UsbDev *d, uint8_t ep_id, UsbRing *ring, uint64_t phys,
                   uint32_t len, bool in, uint32_t timeout_ms);

/* ---- usb_hid.c ---------------------------------------------------- */
bool usb_hid_setup(UsbDev *d, uint8_t iface, uint8_t proto, uint8_t ep_addr,
                   uint16_t maxp, uint8_t interval);
void usb_hid_event(UsbDev *d, uint32_t code, uint32_t resid);
void usb_hid_poll(void);

/* ---- usb_net.c ---------------------------------------------------- */
typedef struct {
    int      kind;                           /* 1 RNDIS, 2 CDC ECM */
    uint8_t  comm_iface, data_iface, data_alt, mac_str;
    uint8_t  in_addr, out_addr;
    uint16_t in_maxp, out_maxp;
} UsbNetInfo;
bool usb_net_setup(UsbDev *d, const UsbNetInfo *ni);
bool usb_net_event(UsbDev *d, uint8_t ep, uint32_t code, uint32_t resid);
void usb_net_gone(UsbDev *d);

/* ---- usb_storage.c ------------------------------------------------ */
/* the time for a wait's limit, 5,000,000 a millisecond; past: whether the
   limit is over (drivers/usb/xhci.c) */
uint64_t usb_tsc(void);
bool usb_past(uint64_t start, uint64_t limit);
void usb_restart_ep(UsbDev *d, uint8_t ep_id, UsbRing *ring);
bool usb_storage_setup(UsbDev *d, uint8_t ep_in, uint8_t ep_out,
                       uint16_t maxp_in, uint16_t maxp_out);
