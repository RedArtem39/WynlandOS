/*
 * WynlandOS - the Realtek RTL8125B Ethernet controller (2.5 Gb/s)
 *
 * After OpenBSD's rge(4): sys/dev/pci/if_rge.c 1.51 and if_rgereg.h,
 *     Copyright (c) 2019, 2020, 2023-2026 Kevin Lo <kevlo@openbsd.org>
 *
 *     Permission to use, copy, modify, and distribute this software for any
 *     purpose with or without fee is hereby granted, provided that the above
 *     copyright notice and this permission notice appear in all copies.
 *
 *     THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 *     WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 *     WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 *     AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL
 *     DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR
 *     PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 *     TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 *     PERFORMANCE OF THIS SOFTWARE.
 *
 * What is here is the 8125B (TXCFG 0x641, PCI revision 05) alone. Left out:
 * the microcode patches for its MAC and PHY (files OpenBSD loads from disk;
 * Linux too runs without them), checksum offload, jumbo frames, VLANs, wake
 * on LAN. No interrupts: net_poll() empties the receive ring on each timer
 * tick, as for the other cards.
 *
 * A thread brings the card up and then watches the cable; every step is on
 * the stick's log at once (a hang leaves its last). boot.cfg "rge=0": off.
 */

#include <wynland/types.h>
#include <wynland/pci.h>
#include <wynland/pmm.h>
#include <wynland/vmm.h>
#include <wynland/memlayout.h>
#include <wynland/sched.h>
#include <wynland/spinlock.h>

extern void serial_write_string(const char *s);
extern void uint_to_hex(uint64_t v, char *buf);
extern void uint_to_str(uint64_t v, char *buf);
extern uint64_t net_tsc_ms(void);
extern void sticklog_flush_now(void);
extern Thread *thread_create(void (*entry)(void *), void *arg);

/* ---- registers (if_rgereg.h) ---------------------------------------- */
#define R_MAC0              0x0000
#define R_MAC4              0x0004
#define R_MAR0              0x0008
#define R_MAR4              0x000c
#define R_TXDESC_LO         0x0020
#define R_TXDESC_HI         0x0024
#define R_INT_CFG0          0x0034
#define R_CMD               0x0037
#define R_IMR               0x0038
#define R_ISR               0x003c
#define R_TXCFG             0x0040
#define R_RXCFG             0x0044
#define R_EECMD             0x0050
#define R_CFG1              0x0052
#define R_CFG2              0x0053
#define R_CFG5              0x0056
#define R_TDFNR             0x0057
#define R_TIMERINT0         0x0058
#define R_TIMERINT1         0x005c
#define R_CSIDR             0x0064
#define R_CSIAR             0x0068
#define R_PHYSTAT           0x006c
#define R_PMCH              0x006f
#define R_EPHYAR            0x0080
#define R_TIMERINT2         0x008c
#define R_TXSTART           0x0090
#define R_MACOCP            0x00b0
#define R_PHYOCP            0x00b8
#define R_DLLPR             0x00d0
#define R_TWICMD            0x00d2
#define R_MCUCMD            0x00d3
#define R_RXMAXSIZE         0x00da
#define R_IM                0x00e2
#define R_RXDESC_LO         0x00e4
#define R_RXDESC_HI         0x00e8
#define R_PPSW              0x00f2
#define R_TIMERINT3         0x00f4
#define R_INTMITI(i)        (0x0a00 + (i) * 4)
#define R_ADDR0             0x19e0
#define R_ADDR1             0x19e4
#define R_RSS_CTRL          0x4500
#define R_RXQUEUE_CTRL      0x4800
#define R_EEE_TXIDLE_TIMER  0x6048

#define CMD_TXENB           0x04
#define CMD_RXENB           0x08
#define CMD_RESET           0x10
#define CMD_STOPREQ         0x80

#define TXCFG_HWREV         0x7cf00000u
#define HWREV_8125B         0x64100000u
#define TXCFG_CONFIG        0x03000700u
#define RXCFG_CONFIG_8125B  0x41000c00u
#define RXCFG_ACCEPT        0x3fu           /* every "accept" bit */
#define RXCFG_INDIV         0x02u
#define RXCFG_MULTI         0x04u
#define RXCFG_BROAD         0x08u

#define EECMD_WRITECFG      0xc0
#define CFG1_SPEED_DOWN     0x10
#define CFG2_CLKREQ_EN      0x80
#define CFG5_PME_STS        0x01
#define MCUCMD_FIFO_EMPTY   0x30
#define MCUCMD_IS_OOB       0x80
#define OCP_BUSY            0x80000000u

#define PHYSTAT_FDX         0x0001
#define PHYSTAT_LINK        0x0002

/* the PHY's standard registers, and their bits */
#define MII_BMCR            0
#define MII_ANAR            4
#define MII_100T2CR         9
#define BMCR_RESET          0x8000
#define BMCR_AUTOEN         0x1000
#define BMCR_STARTNEG       0x0200
#define ANAR_CSMA           0x0001
#define ANAR_10_100         0x01e0          /* 10 and 100 Mb/s, half and full */
#define ANAR_PAUSE          0x0c00
#define GTCR_1000           0x0300          /* 1000BASE-T, half and full */
#define ADV_2500            0x0080          /* (PHY OCP 0xa5d4) */

/* ---- descriptors (the 32-byte ones) --------------------------------- */
#define D_OWN               0x80000000u     /* the card's */
#define D_EOR               0x40000000u     /* the ring's last */
#define TD_SOF              0x20000000u
#define TD_EOF              0x10000000u
#define RD_SOF              0x02000000u
#define RD_EOF              0x01000000u
#define RD_ERR              0x00100000u
#define RD_LEN              0x00003fffu

typedef struct {
    volatile uint32_t cmdsts, extsts;
    volatile uint64_t addr;
    uint32_t rsvd[4];
} __attribute__((packed, aligned(16))) TxDesc;

typedef struct {
    uint32_t rsvd[4];
    volatile uint64_t addr;
    volatile uint32_t extsts, cmdsts;
} __attribute__((packed, aligned(16))) RxDesc;

#define TX_N      256
#define RX_N      1024
#define BUF_SIZE  2048

static volatile uint8_t *g_mmio;
static uint8_t  g_mac[6];
static TxDesc  *g_tx;
static RxDesc  *g_rx;
static uint8_t *g_txbuf, *g_rxbuf;
static uint64_t g_tx_phys, g_rx_phys, g_txbuf_phys, g_rxbuf_phys;
static uint32_t g_tx_i, g_rx_i;
static volatile bool g_link;                /* up, and the cable is in */
static Spinlock g_tx_lock = SPINLOCK_INIT("rge tx");
static uint64_t g_sent, g_got, g_bad, g_full;

/* ---- the log -------------------------------------------------------- */
static void sayx(const char *s)
{
    serial_write_string("rge: ");
    serial_write_string(s);
    serial_write_string("\r\n");
}
static void say(const char *s, uint64_t v)
{
    char b[24];
    uint_to_hex(v, b);
    serial_write_string("rge: ");
    serial_write_string(s);
    serial_write_string(b);
    serial_write_string("\r\n");
}
static void step(const char *s)
{
    sayx(s);
    sticklog_flush_now();
}

/* ---- access ---------------------------------------------------------- */
static inline uint32_t rd4(uint32_t r) { return *(volatile uint32_t *)(g_mmio + r); }
static inline uint16_t rd2(uint32_t r) { return *(volatile uint16_t *)(g_mmio + r); }
static inline uint8_t  rd1(uint32_t r) { return *(volatile uint8_t *)(g_mmio + r); }
static inline void wr4(uint32_t r, uint32_t v) { *(volatile uint32_t *)(g_mmio + r) = v; }
static inline void wr2(uint32_t r, uint16_t v) { *(volatile uint16_t *)(g_mmio + r) = v; }
static inline void wr1(uint32_t r, uint8_t v)  { *(volatile uint8_t *)(g_mmio + r) = v; }
static inline void set1(uint32_t r, uint8_t b) { wr1(r, (uint8_t)(rd1(r) | b)); }
static inline void clr1(uint32_t r, uint8_t b) { wr1(r, (uint8_t)(rd1(r) & ~b)); }
static inline void clr4(uint32_t r, uint32_t b) { wr4(r, rd4(r) & ~b); }

static inline uint64_t tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static void udelay(uint32_t us)
{
    uint64_t per_ms = net_tsc_ms(), t0 = tsc();
    if (!per_ms) per_ms = 5000000;
    while (tsc() - t0 < per_ms * us / 1000) __asm__ volatile("pause");
}

/* the MAC's own processor's registers */
static void mac_wr(uint16_t reg, uint16_t val)
{
    wr4(R_MACOCP, OCP_BUSY | ((uint32_t)(reg >> 1) << 16) | val);
}
static uint16_t mac_rd(uint16_t reg)
{
    wr4(R_MACOCP, (uint32_t)(reg >> 1) << 16);
    return (uint16_t)rd4(R_MACOCP);
}
static void mac_set(uint16_t reg, uint16_t b) { mac_wr(reg, (uint16_t)(mac_rd(reg) | b)); }
static void mac_clr(uint16_t reg, uint16_t b) { mac_wr(reg, (uint16_t)(mac_rd(reg) & ~b)); }
static void mac_mod(uint16_t reg, uint16_t clr, uint16_t b) { mac_wr(reg, (uint16_t)((mac_rd(reg) & ~clr) | b)); }

/* the PHY's */
static uint32_t g_phy_timeouts;
static void phy_wr(uint16_t reg, uint16_t val)
{
    wr4(R_PHYOCP, OCP_BUSY | ((uint32_t)(reg >> 1) << 16) | val);
    for (int i = 0; i < 20000; i++) {
        udelay(1);
        if (!(rd4(R_PHYOCP) & OCP_BUSY)) return;
    }
    g_phy_timeouts++;
}
static uint16_t phy_rd(uint16_t reg)
{
    wr4(R_PHYOCP, (uint32_t)(reg >> 1) << 16);
    for (int i = 0; i < 20000; i++) {
        udelay(1);
        uint32_t v = rd4(R_PHYOCP);
        if (v & OCP_BUSY) return (uint16_t)v;
    }
    g_phy_timeouts++;
    return 0xffff;
}
static void phy_set(uint16_t reg, uint16_t b) { phy_wr(reg, (uint16_t)(phy_rd(reg) | b)); }
static void phy_clr(uint16_t reg, uint16_t b) { phy_wr(reg, (uint16_t)(phy_rd(reg) & ~b)); }
static void phy_mod(uint16_t reg, uint16_t clr, uint16_t b) { phy_wr(reg, (uint16_t)((phy_rd(reg) & ~clr) | b)); }

/* a standard PHY register's place among those */
static uint16_t mii(uint16_t reg) { return (uint16_t)(((0x0a40 + reg / 8) << 4) + (reg % 8) * 2); }

/* the card's own PCI configuration space */
static uint32_t csi_rd(uint32_t reg)
{
    wr4(R_CSIAR, (reg & 0xfff) | (0xfu << 12));
    for (int i = 0; i < 20000; i++) {
        udelay(1);
        if (rd4(R_CSIAR) & OCP_BUSY) break;
    }
    udelay(20);
    return rd4(R_CSIDR);
}
static void csi_wr(uint32_t reg, uint32_t val)
{
    wr4(R_CSIDR, val);
    wr4(R_CSIAR, (reg & 0xfff) | (0xfu << 12) | OCP_BUSY);
    for (int i = 0; i < 20000; i++) {
        udelay(1);
        if (!(rd4(R_CSIAR) & OCP_BUSY)) break;
    }
    udelay(20);
}

/* the PCIe lanes' */
static void ephy_wr(uint16_t reg, uint16_t val)
{
    wr4(R_EPHYAR, ((uint32_t)(reg & 0x7f) << 16) | OCP_BUSY | val);
    for (int i = 0; i < 20000; i++) {
        udelay(1);
        if (!(rd4(R_EPHYAR) & OCP_BUSY)) break;
    }
    udelay(20);
}

/* ---- the card up ----------------------------------------------------- */
static void disable_aspm_clkreq(void)
{
    bool unlock = (rd1(R_EECMD) & EECMD_WRITECFG) != EECMD_WRITECFG;
    if (unlock) set1(R_EECMD, EECMD_WRITECFG);
    clr1(R_CFG2, CFG2_CLKREQ_EN);
    clr1(R_CFG5, CFG5_PME_STS);
    if (unlock) clr1(R_EECMD, EECMD_WRITECFG);
}

static bool reset(void)
{
    clr4(R_RXCFG, RXCFG_ACCEPT);
    set1(R_PPSW, 0x08);                         /* the RXDV gate shut */
    set1(R_CMD, CMD_STOPREQ);
    udelay(200);
    for (int i = 0; i < 3000; i++) {
        udelay(50);
        if ((rd1(R_MCUCMD) & MCUCMD_FIFO_EMPTY) == MCUCMD_FIFO_EMPTY) break;
    }
    for (int i = 0; i < 3000; i++) {
        udelay(50);
        if ((rd2(R_IM) & 0x0103) == 0x0103) break;
    }
    wr1(R_CMD, rd1(R_CMD) & (CMD_TXENB | CMD_RXENB));
    wr1(R_CMD, CMD_RESET);
    for (int i = 0; i < 100; i++) {
        udelay(100);
        if (!(rd1(R_CMD) & CMD_RESET)) return true;
    }
    sayx("the reset never ended");
    return false;
}

static void clear_timers(void)
{
    wr4(R_TIMERINT0, 0);
    wr4(R_TIMERINT1, 0);
    wr4(R_TIMERINT2, 0);
    wr4(R_TIMERINT3, 0);
}

static bool hw_reset(void)
{
    wr4(R_IMR, 0);
    wr4(R_ISR, rd4(R_ISR));
    clear_timers();
    return reset();
}

static void wait_twi(void)
{
    for (int i = 0; i < 10; i++) {
        udelay(100);
        if (rd2(R_TWICMD) & 0x0200) break;
    }
}

/* out of the mode in which the firmware drives it (management, wake on LAN) */
static bool exit_oob(void)
{
    mac_wr(0xc0bc, 0x00ff);                     /* RealWoW off */
    if (!reset()) return false;
    clr1(R_MCUCMD, MCUCMD_IS_OOB);
    mac_clr(0xe8de, 0x4000);
    wait_twi();
    mac_wr(0xc0aa, 0x07d0);
    mac_wr(0xc0a6, 0x01b5);
    mac_wr(0xc01e, 0x5555);
    wait_twi();
    if (mac_rd(0xd42c) & 0x0100) {              /* the PHY in its deep sleep */
        for (int i = 0; i < 100 && (phy_rd(0xa420) & 7) != 2; i++) sched_sleep_ms(1);
        mac_clr(0xd42c, 0x0100);
        phy_clr(0xa466, 0x0001);
        phy_clr(0xa468, 0x000a);
    }
    return true;
}

static bool chip_init(void)
{
    if (!exit_oob()) return false;

    /* the PHY powered */
    set1(R_PMCH, 0xc0);
    phy_wr(mii(MII_BMCR), BMCR_AUTOEN);
    for (int i = 0; i < 100 && (phy_rd(0xa420) & 7) != 3; i++) sched_sleep_ms(1);

    disable_aspm_clkreq();
    clr1(0xf1, 0x80);
    mac_clr(0xd40a, 0x0010);                    /* UPS off */

    /* the MAC's processor: its patches off (and none of ours put in) */
    disable_aspm_clkreq();
    mac_wr(0xfc48, 0);
    for (uint16_t r = 0xfc28; r < 0xfc48; r += 2) mac_wr(r, 0);
    sched_sleep_ms(3);
    mac_wr(0xfc26, 0);
    mac_mod(0xe446, 0x0003, 0);

    csi_wr(0x108, csi_rd(0x108) | 0x00100000);
    return hw_reset();
}

static bool phy_config(void)
{
    static const struct { uint16_t reg, val; } ephy[] = {
        { 0x000b, 0xa908 }, { 0x001e, 0x20eb }, { 0x0022, 0x0023 }, { 0x0002, 0x60c2 }, { 0x0029, 0xff00 },
        { 0x004b, 0xa908 }, { 0x005e, 0x28eb }, { 0x0062, 0x0023 }, { 0x0042, 0x60c2 }, { 0x0069, 0xff00 },
    };
    for (unsigned i = 0; i < sizeof ephy / sizeof ephy[0]; i++) ephy_wr(ephy[i].reg, ephy[i].val);

    /* reset, with nothing to offer the other end meanwhile */
    phy_clr(mii(MII_ANAR), ANAR_10_100);
    phy_clr(mii(MII_100T2CR), GTCR_1000);
    phy_clr(0xa5d4, ADV_2500);
    phy_wr(mii(MII_BMCR), BMCR_RESET | BMCR_AUTOEN | BMCR_STARTNEG);
    int i;
    for (i = 0; i < 2500 && (phy_rd(mii(MII_BMCR)) & BMCR_RESET); i++) sched_sleep_ms(1);
    if (i == 2500) { sayx("the PHY's reset never ended"); return false; }

    phy_wr(0xa436, 0x801e);
    say("the PHY's microcode version (0xB99: the newest): ", phy_rd(0xa438));

    /* (rge_phy_config_mac_r25b) */
    phy_set(0xa442, 0x0800);
    phy_mod(0xac46, 0x00f0, 0x0090);
    phy_mod(0xad30, 0x0003, 0x0001);
    phy_wr(0xb87c, 0x80f5);
    phy_wr(0xb87e, 0x760e);
    phy_wr(0xb87c, 0x8107);
    phy_wr(0xb87e, 0x360e);
    phy_wr(0xb87c, 0x8551);
    phy_mod(0xb87e, 0xff00, 0x0800);
    phy_mod(0xbf00, 0xe000, 0xa000);
    phy_mod(0xbf46, 0x0f00, 0x0300);
    for (i = 0; i < 10; i++) {
        phy_wr(0xa436, (uint16_t)(0x8044 + i * 6));
        phy_wr(0xa438, 0x2417);
    }
    phy_set(0xa4ca, 0x0040);
    phy_mod(0xbf84, 0xe000, 0xa000);
    phy_wr(0xa436, 0x8170);
    phy_mod(0xa438, 0x2700, 0xd800);
    phy_set(0xa424, 0x0008);

    phy_clr(0xa5b4, 0x8000);
    /* EEE (the link asleep between packets) off */
    mac_clr(0xe040, 0x0003);
    phy_set(0xa432, 0x0010);
    phy_clr(0xa5d0, 0x0006);
    phy_clr(0xa6d4, 0x0001);
    phy_clr(0xa6d8, 0x0010);
    phy_clr(0xa428, 0x0080);
    phy_clr(0xa4a2, 0x0200);
    mac_clr(0xe052, 0x0001);
    phy_clr(0xa442, 0x3000);
    phy_clr(0xa430, 0x8000);
    return true;
}

static void set_mac(void)
{
    set1(R_EECMD, EECMD_WRITECFG);
    wr4(R_MAC0, (uint32_t)g_mac[3] << 24 | (uint32_t)g_mac[2] << 16 | (uint32_t)g_mac[1] << 8 | g_mac[0]);
    wr4(R_MAC4, (uint32_t)g_mac[5] << 8 | g_mac[4]);
    clr1(R_EECMD, EECMD_WRITECFG);
}

static bool get_mac(void)
{
    uint32_t lo = rd4(R_ADDR0), hi = rd2(R_ADDR1);      /* the burnt-in one */
    if (!lo || lo == 0xffffffffu || (lo & 1)) { lo = rd4(R_MAC0); hi = rd4(R_MAC4) & 0xffff; }
    for (int i = 0; i < 4; i++) g_mac[i] = (uint8_t)(lo >> (i * 8));
    g_mac[4] = (uint8_t)hi;
    g_mac[5] = (uint8_t)(hi >> 8);
    return lo && lo != 0xffffffffu && !(lo & 1);
}

static void rx_give(uint32_t i)
{
    RxDesc *d = &g_rx[i];
    d->addr = g_rxbuf_phys + (uint64_t)i * BUF_SIZE;    /* (the card wrote over it) */
    d->extsts = 0;
    __asm__ volatile("sfence" ::: "memory");
    d->cmdsts = D_OWN | (i == RX_N - 1 ? D_EOR : 0) | BUF_SIZE;
}

static void *dma(uint32_t bytes, uint64_t *phys)
{
    uint32_t pages = (bytes + 4095) / 4096;
    void *p = pmm_alloc_contiguous(pages);
    if (!p) return NULL;
    *phys = (uint64_t)(uintptr_t)p;
    void *v = P2V(*phys);
    memset(v, 0, (size_t)pages * 4096);
    return v;
}

static bool rings(void)
{
    g_tx = dma(TX_N * sizeof(TxDesc), &g_tx_phys);
    g_rx = dma(RX_N * sizeof(RxDesc), &g_rx_phys);
    g_txbuf = dma(TX_N * BUF_SIZE, &g_txbuf_phys);
    g_rxbuf = dma(RX_N * BUF_SIZE, &g_rxbuf_phys);
    if (!g_tx || !g_rx || !g_txbuf || !g_rxbuf) return false;
    g_tx[TX_N - 1].cmdsts = D_EOR;
    for (uint32_t i = 0; i < RX_N; i++) rx_give(i);
    return true;
}

/* (rge_init, for one queue of each kind) */
static bool card_init(void)
{
    clr4(R_RXCFG, RXCFG_ACCEPT);
    if (!hw_reset()) return false;
    mac_clr(0xc0ac, 0x1f80);
    set_mac();
    step("the chip's init");
    if (!chip_init()) return false;
    step("the PHY");
    if (!phy_config()) return false;
    step("the MAC");

    set1(R_EECMD, EECMD_WRITECFG);
    clr1(0xf1, 0x80);
    disable_aspm_clkreq();
    wr2(R_EEE_TXIDLE_TIMER, 1500 + 14 + 32);

    wr4(R_RXDESC_LO, (uint32_t)g_rx_phys);
    wr4(R_RXDESC_HI, (uint32_t)(g_rx_phys >> 32));
    wr4(R_TXDESC_LO, (uint32_t)g_tx_phys);
    wr4(R_TXDESC_HI, (uint32_t)(g_tx_phys >> 32));

    wr4(R_RXCFG, RXCFG_CONFIG_8125B);
    wr4(R_TXCFG, TXCFG_CONFIG);
    csi_wr(0x70c, (csi_rd(0x70c) & ~0x3f000000u) | 0x27000000u);
    wr2(0x0382, 0x221b);
    wr4(R_RSS_CTRL, 0);
    wr2(R_RXQUEUE_CTRL, rd2(R_RXQUEUE_CTRL) & (uint16_t)~0x001c);
    clr1(R_CFG1, CFG1_SPEED_DOWN);

    mac_wr(0xc140, 0xffff);
    mac_wr(0xc142, 0xffff);
    mac_set(0xeb58, 0x0001);
    mac_mod(0xe614, 0x0700, 0x0200);
    mac_mod(0xe63e, 0x0c00, 0);
    mac_mod(0xe63e, 0x0030, 0x0020);
    mac_clr(0xc0b4, 0x0001);
    mac_set(0xc0b4, 0x0001);
    mac_set(0xc0b4, 0x000c);
    mac_mod(0xeb6a, 0x00ff, 0x0033);
    mac_mod(0xeb50, 0x03e0, 0x0040);
    mac_clr(0xe056, 0x00f0);
    wr1(R_TDFNR, 0x10);
    mac_clr(0xe040, 0x1000);
    mac_mod(0xea1c, 0x0003, 0x0001);
    mac_wr(0xe0c0, 0x4000);
    mac_set(0xe052, 0x0060);
    mac_clr(0xe052, 0x0088);
    mac_mod(0xd430, 0x0fff, 0x045f);
    set1(R_DLLPR, 0x40 | 0x80);
    set1(R_PPSW, 0x40);
    mac_clr(0xe080, 0x0002);                    /* EEE plus off */
    mac_clr(0xea1c, 0x0004);
    mac_set(0xeb54, 0x0001);                    /* the filter table cleared */
    udelay(1);
    mac_clr(0xeb54, 0x0001);
    wr2(0x1880, rd2(0x1880) & (uint16_t)~0x0030);
    clr1(R_INT_CFG0, 0x01);
    clear_timers();
    for (int i = 0; i < 32; i++) wr4(R_INTMITI(i), 0);
    mac_set(0xc0ac, 0x1f80);
    mac_wr(0xe098, 0xc302);
    mac_clr(0xe032, 0x0003);
    csi_wr(0x98, csi_rd(0x98) & ~0x0000ff00u);
    udelay(20);
    mac_clr(0xe092, 0x00ff);

    wr2(R_RXMAXSIZE, 1536);                     /* (a buffer holds a whole frame) */
    clr1(R_PPSW, 0x08);                         /* the RXDV gate open */

    /* our address and broadcasts; of multicasts none */
    wr4(R_RXCFG, (rd4(R_RXCFG) & ~RXCFG_ACCEPT) | RXCFG_INDIV | RXCFG_BROAD | RXCFG_MULTI);
    wr4(R_MAR0, 0);
    wr4(R_MAR4, 0);
    disable_aspm_clkreq();
    clr1(R_EECMD, EECMD_WRITECFG);
    udelay(10);

    /* speeds: everything up to 2.5 Gb/s */
    phy_clr(0xa428, 0x0200);
    phy_clr(0xa5ea, 0x0001);
    phy_wr(mii(MII_ANAR), ANAR_CSMA | ANAR_10_100 | ANAR_PAUSE);
    phy_wr(mii(MII_100T2CR), GTCR_1000);
    phy_set(0xa5d4, ADV_2500);
    phy_wr(mii(MII_BMCR), BMCR_RESET | BMCR_AUTOEN | BMCR_STARTNEG);

    wr1(R_CMD, CMD_TXENB | CMD_RXENB);
    wr4(R_IMR, 0);                              /* (polled: no interrupts) */
    if (g_phy_timeouts) say("PHY accesses without an answer: ", g_phy_timeouts);
    return true;
}

/* ---- what the network stack uses (net.c) ----------------------------- */
bool rge_net_ready(void) { return g_link; }
void rge_net_get_mac(uint8_t *mac) { memcpy(mac, g_mac, 6); }

bool rge_net_send(const void *data, uint32_t len)
{
    if (!g_link || len < 14 || len > 1514) return false;
    uint64_t fl = spin_lock_irqsave(&g_tx_lock);
    uint32_t i = g_tx_i;
    TxDesc *d = &g_tx[i];
    if (d->cmdsts & D_OWN) {                    /* all of the ring is waiting */
        g_full++;
        spin_unlock_irqrestore(&g_tx_lock, fl);
        return false;
    }
    uint8_t *b = g_txbuf + (size_t)i * BUF_SIZE;
    memcpy(b, data, len);
    if (len < 60) { memset(b + len, 0, 60 - len); len = 60; }
    d->addr = g_txbuf_phys + (uint64_t)i * BUF_SIZE;
    d->extsts = 0;
    __asm__ volatile("sfence" ::: "memory");
    d->cmdsts = D_OWN | TD_SOF | TD_EOF | (i == TX_N - 1 ? D_EOR : 0) | len;
    __asm__ volatile("mfence" ::: "memory");
    g_tx_i = (i + 1) % TX_N;
    g_sent++;
    wr2(R_TXSTART, 1);
    spin_unlock_irqrestore(&g_tx_lock, fl);
    return true;
}

/* one frame into buf; 0: none. (One caller at a time: net_poll().) */
int rge_net_receive(void *buf, uint32_t max)
{
    if (!g_link) return 0;
    for (uint32_t n = 0; n < RX_N; n++) {
        uint32_t i = g_rx_i, st = g_rx[i].cmdsts;
        if (st & D_OWN) return 0;
        __asm__ volatile("lfence" ::: "memory");
        uint32_t len = st & RD_LEN;
        bool ok = !(st & RD_ERR) && (st & (RD_SOF | RD_EOF)) == (RD_SOF | RD_EOF) && len >= 14 + 4 && len <= BUF_SIZE;
        if (ok) {
            len -= 4;                           /* (the checksum at its end) */
            if (len > max) len = max;
            memcpy(buf, g_rxbuf + (size_t)i * BUF_SIZE, len);
            g_got++;
        } else g_bad++;
        rx_give(i);
        g_rx_i = (i + 1) % RX_N;
        if (ok) return (int)len;
    }
    return 0;
}

/* ---- the thread: the card up, then its cable ------------------------- */
static void say_state(void)
{
    say("sent ", g_sent);
    say("  received ", g_got);
    say("  received damaged ", g_bad);
    say("  not sent (the ring full) ", g_full);
    say("  tx/rx position ", (uint64_t)g_tx_i << 16 | g_rx_i);
    say("  the last descriptors, sent ", g_tx[(g_tx_i + TX_N - 1) % TX_N].cmdsts);
    say("    to be received ", g_rx[g_rx_i].cmdsts);
    say("  PHYSTAT ", rd4(R_PHYSTAT));
    say("  CMD ", rd1(R_CMD));
    say("  ISR ", rd4(R_ISR));
    say("  RXCFG ", rd4(R_RXCFG));
}

static void say_link(uint32_t st)
{
    const char *mbit = st & 0x0400 ? "2500" : st & 0x0010 ? "1000" : st & 0x0008 ? "100" : st & 0x0004 ? "10" : "?";
    serial_write_string("rge: the cable is in: ");
    serial_write_string(mbit);
    serial_write_string(st & PHYSTAT_FDX ? " Mb/s, full duplex\r\n" : " Mb/s, half duplex\r\n");
}

static uint8_t g_bus, g_slot, g_func;

static bool find(void)
{
    extern void pci_scan_breath(void);
    for (uint32_t bus = 0; bus < 256; bus++, pci_scan_breath())
        for (uint8_t slot = 0; slot < 32; slot++)
            for (uint8_t func = 0; func < 8; func++) {
                uint32_t id = pci_read_config((uint8_t)bus, slot, func, 0x00);
                if ((id & 0xffff) == 0xffff) {
                    if (func == 0) break;
                    continue;
                }
                if (id == 0x812510ecu) {
                    g_bus = (uint8_t)bus;
                    g_slot = slot;
                    g_func = func;
                    return true;
                }
                if (func == 0 && !((pci_read_config((uint8_t)bus, slot, 0, 0x0C) >> 16) & 0x80)) break;
            }
    return false;
}

static void pci_up(void)
{
    uint8_t cap = pci_read_config(g_bus, g_slot, g_func, 0x34) & 0xFC;
    for (int n = 0; cap && n < 32; n++) {
        uint32_t h = pci_read_config(g_bus, g_slot, g_func, cap);
        if ((h & 0xff) == 0x01) {                               /* power: D0 */
            uint32_t pm = pci_read_config(g_bus, g_slot, g_func, (uint8_t)(cap + 4));
            if (pm & 3) {
                say("was asleep, D", pm & 3);
                pci_write_config(g_bus, g_slot, g_func, (uint8_t)(cap + 4), pm & ~3u);
                sched_sleep_ms(20);
            }
        } else if ((h & 0xff) == 0x10) {                        /* PCIe: ASPM and clock PM off */
            uint32_t lc = pci_read_config(g_bus, g_slot, g_func, (uint8_t)(cap + 0x10));
            pci_write_config(g_bus, g_slot, g_func, (uint8_t)(cap + 0x10), lc & 0xffffu & ~0x103u);
        }
        cap = (h >> 8) & 0xFC;
    }
    /* its memory and DMA on, its interrupt line off */
    uint32_t cmd = pci_read_config(g_bus, g_slot, g_func, 0x04);
    pci_write_config(g_bus, g_slot, g_func, 0x04, (cmd | 0x6u | (1u << 10)) & 0xFFFFu);
}

static void rge_thread(void *arg)
{
    (void)arg;
    if (!find()) { sayx("no RTL8125"); return; }
    say("RTL8125 at bus/slot/function ", (uint64_t)g_bus << 16 | (uint64_t)g_slot << 8 | g_func);
    say("  revision ", pci_read_config(g_bus, g_slot, g_func, 0x08) & 0xFF);
    say("  subsystem ", pci_read_config(g_bus, g_slot, g_func, 0x2C));
    step("PCI");
    pci_up();

    /* its registers: BAR2, in memory */
    uint32_t lo = pci_read_config(g_bus, g_slot, g_func, 0x18);
    uint64_t bar = lo & ~0xFull;
    if ((lo & 0x6) == 0x4) bar |= (uint64_t)pci_read_config(g_bus, g_slot, g_func, 0x1C) << 32;
    say("  registers at ", bar);
    if (!bar || (lo & 1)) { sayx("no registers: given up"); return; }
    g_mmio = (volatile uint8_t *)vmm_map_mmio(bar, 0x10000);
    if (!g_mmio) { sayx("its registers could not be mapped"); return; }

    uint32_t txcfg = rd4(R_TXCFG);
    say("  TXCFG (the chip's version) ", txcfg);
    if (txcfg == 0xffffffffu || (txcfg & TXCFG_HWREV) != HWREV_8125B) {
        step("not an RTL8125B: left alone");
        return;
    }
    if (!get_mac()) { step("no valid address in it: given up"); return; }
    say("  address ", (uint64_t)g_mac[0] << 40 | (uint64_t)g_mac[1] << 32 | (uint64_t)g_mac[2] << 24 |
                      (uint64_t)g_mac[3] << 16 | (uint64_t)g_mac[4] << 8 | g_mac[5]);
    if (!rings()) { step("no memory"); return; }
    if (!card_init()) { step("the card did not come up"); return; }
    step("up: waiting for the cable");

    uint32_t ms = 0, since = 0;
    for (;;) {
        uint32_t st = rd4(R_PHYSTAT);
        bool link = st != 0xffffffffu && (st & PHYSTAT_LINK);
        if (link != g_link) {
            g_link = link;
            since = ms;
            if (link) say_link(st);
            else sayx("the cable is out");
            sticklog_flush_now();
        }
        wr4(R_ISR, rd4(R_ISR));
        /* how it goes: a few seconds after the link, and half a minute */
        if ((link && (ms - since == 5000 || ms - since == 30000)) || (!link && ms == 20000)) {
            say_state();
            sticklog_flush_now();
        }
        sched_sleep_ms(250);
        ms += 250;
    }
}

void rge_start(const char *cfg)
{
    for (const char *p = cfg; p && *p; p++)
        if ((p == cfg || p[-1] == '\n') && p[0] == 'r' && p[1] == 'g' && p[2] == 'e' && p[3] == '=' && p[4] == '0') {
            sayx("off (boot.cfg)");
            return;
        }
    thread_create(rge_thread, NULL);
}
