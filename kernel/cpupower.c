/*
 * WynlandOS - the CPU's own speed control (Intel HWP, "Speed Shift"), as
 * Linux's intel_pstate in active mode: the hardware picks the frequency
 * itself, between the lowest and the highest it can (turbo included),
 * steered by one hint -- the energy/performance preference (EPP: 0 all
 * for speed, 255 all for saving). Before this nothing set it: the CPU ran
 * as the firmware left it.
 *
 * Intel only, when CPUID leaf 6 says HWP and EPP are there, not under a
 * hypervisor (its MSRs may not be). IA32_PM_ENABLE (0x770) turns HWP on
 * for the whole package, once (it stays on until a reset);
 * IA32_HWP_REQUEST (0x774) is each logical CPU's own: a new request is
 * published here and every core writes it at its next timer tick
 * (cpupower_tick(), kernel/irq.c).
 *
 * The profile (low-power / balanced / performance) comes from
 * /sys/firmware/acpi/platform_profile (drivers/acpi/uacpi/wynland_power.c).
 */
#include <wynland/types.h>
#include <wynland/smp.h>

extern void serial_write_string(const char *s);
extern void uint_to_str(uint64_t v, char *b);

static inline void cpuid4(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}
static inline uint64_t rdmsr64(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr64(uint32_t msr, uint64_t v)
{
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static int g_hwp = -1;                /* -1 not looked yet; 0 none; 1 on */
static uint32_t g_lowest, g_highest;
static volatile uint64_t g_req;       /* the request every core is to write */
static volatile uint32_t g_gen;       /* bumped with each new one */
static uint32_t g_done[MAX_CPUS];     /* the one each core wrote */

static void say_dec(uint64_t v) { char b[24]; uint_to_str(v, b); serial_write_string(b); }

static bool probe(void)
{
    if (g_hwp >= 0) return g_hwp == 1;
    g_hwp = 0;
    uint32_t a, b, c, d;
    cpuid4(0, &a, &b, &c, &d);
    if (b != 0x756E6547 || d != 0x49656E69 || c != 0x6C65746E || a < 6) return false;   /* GenuineIntel */
    cpuid4(1, &a, &b, &c, &d);
    if (c & (1u << 31)) return false;                    /* a hypervisor */
    cpuid4(6, &a, &b, &c, &d);
    /* bit 7 HWP, bit 10 the EPP field */
    if (!(a & (1u << 7)) || !(a & (1u << 10))) {
        serial_write_string("CPU: no HWP with EPP: its speed stays as the firmware set it\n");
        return false;
    }
    if (!(rdmsr64(0x770) & 1)) wrmsr64(0x770, 1);        /* IA32_PM_ENABLE */
    uint64_t cap = rdmsr64(0x771);                       /* IA32_HWP_CAPABILITIES */
    g_highest = (uint32_t)(cap & 0xFF);
    uint32_t guaranteed = (uint32_t)((cap >> 8) & 0xFF), efficient = (uint32_t)((cap >> 16) & 0xFF);
    g_lowest = (uint32_t)((cap >> 24) & 0xFF);
    serial_write_string("CPU: HWP on -- lowest "); say_dec(g_lowest);
    serial_write_string(", most efficient "); say_dec(efficient);
    serial_write_string(", guaranteed "); say_dec(guaranteed);
    serial_write_string(", highest "); say_dec(g_highest);
    serial_write_string(" (x100 MHz)\n");
    g_hwp = 1;
    return true;
}

/* the preference for every core: 0 performance .. 255 power; -1: no HWP */
int cpupower_set_epp(int epp)
{
    if (!probe()) return -1;
    if (epp < 0) epp = 0;
    if (epp > 255) epp = 255;
    /* min = lowest, max = highest (turbo), desired 0 (the hardware's own
       choice), the preference; the activity window left to it */
    g_req = (uint64_t)g_lowest | ((uint64_t)g_highest << 8) | ((uint64_t)epp << 24);
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_RELEASE);
    serial_write_string("CPU: energy preference "); say_dec((uint64_t)epp); serial_write_string("\n");
    return 0;
}

/* each core's timer tick: a new request written here, on this core */
void cpupower_tick(void)
{
    if (g_hwp != 1) return;
    uint32_t gen = __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE);
    uint32_t id = this_cpu()->id;
    if (id >= MAX_CPUS || g_done[id] == gen) return;
    wrmsr64(0x774, g_req);                               /* IA32_HWP_REQUEST */
    g_done[id] = gen;
}
