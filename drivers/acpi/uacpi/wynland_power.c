/*
 * WynlandOS - what the firmware says about power, for the system and the
 * shell (the uACPI side; the files are drivers/fs/ext2.c's):
 *
 *   /sys/class/power_supply/BAT0/...   the battery, as Linux's ACPI battery
 *   /sys/class/power_supply/AC0/...    the charger    driver shows it (its
 *                                      names from the ACPI devices' own)
 *   /proc/acpi/button/lid/LID0/state   "open" / "closed"
 *   /dev/acpi                          the events, a line each, in acpid's
 *                                      words ("button/lid LID close", ...);
 *                                      a read waits for the next one
 *   /sys/firmware/acpi/platform_profile(_choices)
 *                                      low-power / balanced / performance:
 *                                      the CPU's energy preference
 *                                      (kernel/cpupower.c) and, on an ASUS,
 *                                      the firmware's fan/power policy
 *
 * The brightness keys: a Notify 0x86/0x87 on the display's ACPI video
 * output (one with _BCM), or an ASUS hotkey code (ATKD's WMI events) --
 * the panel's backlight goes a step up or down (drivers/gpu/i915_display.c).
 *
 * Everything here runs on the ACPI thread (drivers/acpi/uacpi/
 * wynland_glue.c); the files read a published copy. (No kernel headers:
 * see the note in wynland_glue.c.)
 */
#include <uacpi/kernel_api.h>
#include <uacpi/uacpi.h>
#include <uacpi/namespace.h>
#include <uacpi/utilities.h>
#include <uacpi/status.h>
#include <uacpi/types.h>
#include <uacpi/tables.h>
#include <uacpi/acpi.h>

typedef unsigned long long u64k;
extern void serial_write_string(const char *s);
extern void uint_to_str(u64k v, char *b);
extern void uint_to_hex(u64k v, char *b);
extern u64k sched_clock_ns(void);
extern unsigned int i915_backlight_max(void);
extern unsigned int i915_backlight_get(void);
extern void i915_backlight_set(unsigned int v);
extern int cpupower_set_epp(int epp);      /* kernel/cpupower.c: 0 performance .. 255 power; -1 no HWP */

static void say(const char *s) { serial_write_string(s); }
static void say_dec(u64k v) { char b[24]; uint_to_str(v, b); serial_write_string(b); }
static void say_hex(u64k v) { char b[24]; uint_to_hex(v, b); serial_write_string(b); }

static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
/* out += s, bounded */
static void put(char *out, int *n, int cap, const char *s) { while (*s && *n < cap - 1) out[(*n)++] = *s++; out[*n] = 0; }
static void put_u(char *out, int *n, int cap, u64k v) { char b[24]; uint_to_str(v, b); put(out, n, cap, b); }

/* ---- the events: a ring of lines, each reader its own place ----------- */

#define EV_N    64
#define EV_LEN  80
static char g_ev[EV_N][EV_LEN];
static volatile u64k g_ev_head;        /* lines ever written */
static volatile int g_ev_lock;

static void event(const char *a, const char *b, const char *c, const char *d)
{
    while (__atomic_exchange_n(&g_ev_lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    char *l = g_ev[g_ev_head % EV_N];
    int n = 0;
    put(l, &n, EV_LEN, a);
    if (b) { put(l, &n, EV_LEN, " "); put(l, &n, EV_LEN, b); }
    if (c) { put(l, &n, EV_LEN, " "); put(l, &n, EV_LEN, c); }
    if (d) { put(l, &n, EV_LEN, " "); put(l, &n, EV_LEN, d); }
    put(l, &n, EV_LEN, "\n");
    __atomic_store_n(&g_ev_head, g_ev_head + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ev_lock, 0, __ATOMIC_RELEASE);
    say("ACPI event: "); say(l);
}
static void hex8(char *b, u64k v) { static const char x[] = "0123456789abcdef"; for (int i = 7; i >= 0; i--) { b[i] = x[v & 15]; v >>= 4; } b[8] = 0; }

/* where a new reader starts: only what comes after it opened */
u64k acpi_event_head(void) { return __atomic_load_n(&g_ev_head, __ATOMIC_ACQUIRE); }
/* the lines after *pos (as many whole ones as fit); 0: none yet */
int acpi_event_read(u64k *pos, char *buf, int size)
{
    u64k head = __atomic_load_n(&g_ev_head, __ATOMIC_ACQUIRE);
    if (*pos + EV_N < head) *pos = head - EV_N;        /* (fell behind: the oldest kept) */
    int n = 0;
    while (*pos < head) {
        const char *l = g_ev[*pos % EV_N];
        int k = slen(l);
        if (n + k > size) break;
        for (int i = 0; i < k; i++) buf[n + i] = l[i];
        n += k;
        (*pos)++;
    }
    return n;
}

/* ---- the battery and the charger -------------------------------------- */

typedef struct {
    int present;
    char status[16], level[12], tech[12];
    int capacity;                  /* % */
    int mah;                       /* charge_* (uAh, uA) instead of energy_* (uWh, uW) */
    u64k now, full, design, rate, volt, volt_design;
    int cycles;
    char model[24], maker[24], serial[24];
} Bat;
static Bat g_bat[2];
static volatile int g_bat_pub = -1;      /* which copy the files read; -1: no battery */
static uacpi_namespace_node *g_bat_node, *g_ac_node, *g_lid_node, *g_atkd;
static char g_bat_name[5], g_ac_name[5], g_lid_name[5];
static volatile int g_ac_online = -1, g_lid_open = -1;

static void node_name(uacpi_namespace_node *n, char out[5])
{
    uacpi_object_name nm = uacpi_namespace_node_name(n);
    int k = 0;
    for (int i = 0; i < 4; i++) if (nm.text[i] != '_') out[k++] = nm.text[i];
    out[k] = 0;
}
static u64k pkg_int(uacpi_object_array *a, uacpi_size i)
{
    uacpi_u64 v = 0;
    if (i >= a->count || uacpi_object_get_integer(a->objects[i], &v) != UACPI_STATUS_OK || v == 0xFFFFFFFFull) return 0;
    return v;
}
static void pkg_str(uacpi_object_array *a, uacpi_size i, char *out, int cap)
{
    out[0] = 0;
    uacpi_data_view d;
    if (i >= a->count || uacpi_object_get_string_or_buffer(a->objects[i], &d) != UACPI_STATUS_OK) return;
    int n = 0;
    for (uacpi_size k = 0; k < d.length && n < cap - 1 && d.const_bytes[k]; k++)
        if (d.const_bytes[k] >= 32 && d.const_bytes[k] < 127) out[n++] = (char)d.const_bytes[k];
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
}
static void copy(char *d, const char *s, int cap) { int n = 0; while (s[n] && n < cap - 1) { d[n] = s[n]; n++; } d[n] = 0; }

static void ac_refresh(void)
{
    if (!g_ac_node) return;
    uacpi_u64 v;
    if (uacpi_eval_simple_integer(g_ac_node, "_PSR", &v) == UACPI_STATUS_OK) g_ac_online = v ? 1 : 0;
}

static void bat_refresh(void)
{
    if (!g_bat_node) return;
    int w = g_bat_pub == 0 ? 1 : 0;
    Bat *b = &g_bat[w];
    for (unsigned i = 0; i < sizeof *b; i++) ((char *)b)[i] = 0;
    uacpi_u32 sta = 0;
    uacpi_eval_sta(g_bat_node, &sta);
    b->present = (sta & 0x10) != 0;
    if (b->present) {
        uacpi_object *o = 0;
        uacpi_object_array a;
        int base = 1;
        if (uacpi_eval_simple_package(g_bat_node, "_BIX", &o) != UACPI_STATUS_OK) {
            base = 0;
            if (uacpi_eval_simple_package(g_bat_node, "_BIF", &o) != UACPI_STATUS_OK) o = 0;
        }
        if (o && uacpi_object_get_package(o, &a) == UACPI_STATUS_OK && a.count >= (uacpi_size)base + 13) {
            b->mah = pkg_int(&a, base + 0) == 1;
            b->design = pkg_int(&a, base + 1) * 1000;
            b->full = pkg_int(&a, base + 2) * 1000;
            copy(b->tech, pkg_int(&a, base + 3) ? "Li-ion" : "Unknown", sizeof b->tech);
            b->volt_design = pkg_int(&a, base + 4) * 1000;
            if (base) b->cycles = (int)pkg_int(&a, 8);
            int m = base ? 16 : 9;
            pkg_str(&a, m, b->model, sizeof b->model);
            pkg_str(&a, m + 1, b->serial, sizeof b->serial);
            pkg_str(&a, m + 3, b->maker, sizeof b->maker);
        }
        if (o) uacpi_object_unref(o);
        o = 0;
        u64k st = 0;
        if (uacpi_eval_simple_package(g_bat_node, "_BST", &o) == UACPI_STATUS_OK &&
            uacpi_object_get_package(o, &a) == UACPI_STATUS_OK && a.count >= 4) {
            st = pkg_int(&a, 0);
            b->rate = pkg_int(&a, 1) * 1000;
            b->now = pkg_int(&a, 2) * 1000;
            b->volt = pkg_int(&a, 3) * 1000;
        }
        if (o) uacpi_object_unref(o);
        u64k full = b->full ? b->full : b->design;
        b->capacity = full ? (int)(b->now * 100 / full) : 0;
        if (b->capacity > 100) b->capacity = 100;
        /* as Linux's: on the charger and not charging is "Full" near the
           top (this laptop says "discharging, rate 0" then), else "Not
           charging" (a charge limit) */
        const char *s;
        if (st & 2) s = "Charging";
        else if ((st & 1) && !(g_ac_online == 1 && b->rate == 0)) s = "Discharging";
        else if (g_ac_online == 1) s = b->capacity >= 95 ? "Full" : "Not charging";
        else s = st & 1 ? "Discharging" : "Unknown";
        copy(b->status, s, sizeof b->status);
        copy(b->level, (st & 4) ? "Critical" : b->capacity >= 100 ? "Full" : b->capacity > 80 ? "High" : b->capacity < 10 ? "Low" : "Normal", sizeof b->level);
    }
    __atomic_store_n(&g_bat_pub, w, __ATOMIC_RELEASE);
}

static void lid_refresh(void)
{
    if (!g_lid_node) return;
    uacpi_u64 v;
    if (uacpi_eval_simple_integer(g_lid_node, "_LID", &v) == UACPI_STATUS_OK) g_lid_open = v ? 1 : 0;
}

/* a file under /sys/class/power_supply/: "BAT0/capacity" and the like
   into out; -1: no such file */
int acpi_ps_attr(const char *rel, char *out, int cap)
{
    int n = 0;
    out[0] = 0;
    /* which supply */
    const char *a = 0;
    int bat = 0;
    if (g_bat_name[0]) { int k = slen(g_bat_name), i = 0; while (i < k && rel[i] == g_bat_name[i]) i++; if (i == k && rel[k] == '/') { a = rel + k + 1; bat = 1; } }
    if (!a && g_ac_name[0]) { int k = slen(g_ac_name), i = 0; while (i < k && rel[i] == g_ac_name[i]) i++; if (i == k && rel[k] == '/') a = rel + k + 1; }
    if (!a) return -1;
    if (!bat) {
        int on = g_ac_online == 1;
        if (seq(a, "type")) put(out, &n, cap, "Mains\n");
        else if (seq(a, "online")) put(out, &n, cap, on ? "1\n" : "0\n");
        else if (seq(a, "uevent")) {
            put(out, &n, cap, "POWER_SUPPLY_NAME="); put(out, &n, cap, g_ac_name);
            put(out, &n, cap, "\nPOWER_SUPPLY_TYPE=Mains\nPOWER_SUPPLY_ONLINE="); put(out, &n, cap, on ? "1\n" : "0\n");
        } else return -1;
        return n;
    }
    int p = __atomic_load_n(&g_bat_pub, __ATOMIC_ACQUIRE);
    if (p < 0) return -1;
    const Bat *b = &g_bat[p];
    /* charge_* (uAh) or energy_* (uWh), as the battery counts */
    const char *E = b->mah ? "charge" : "energy";
    char n_now[24], n_full[24], n_design[32];
    { int k = 0; put(n_now, &k, sizeof n_now, E); put(n_now, &k, sizeof n_now, "_now"); }
    { int k = 0; put(n_full, &k, sizeof n_full, E); put(n_full, &k, sizeof n_full, "_full"); }
    { int k = 0; put(n_design, &k, sizeof n_design, E); put(n_design, &k, sizeof n_design, "_full_design"); }
    #define IS(x) seq(a, x)
    if (IS("type")) put(out, &n, cap, "Battery\n");
    else if (IS("present")) put(out, &n, cap, b->present ? "1\n" : "0\n");
    else if (!b->present && !IS("uevent")) return -1;
    else if (IS("status")) { put(out, &n, cap, b->status); put(out, &n, cap, "\n"); }
    else if (IS("capacity")) { put_u(out, &n, cap, (u64k)b->capacity); put(out, &n, cap, "\n"); }
    else if (IS("capacity_level")) { put(out, &n, cap, b->level); put(out, &n, cap, "\n"); }
    else if (IS(n_now)) { put_u(out, &n, cap, b->now); put(out, &n, cap, "\n"); }
    else if (IS(n_full)) { put_u(out, &n, cap, b->full); put(out, &n, cap, "\n"); }
    else if (IS(n_design)) { put_u(out, &n, cap, b->design); put(out, &n, cap, "\n"); }
    else if (IS(b->mah ? "current_now" : "power_now")) { put_u(out, &n, cap, b->rate); put(out, &n, cap, "\n"); }
    else if (IS("voltage_now")) { put_u(out, &n, cap, b->volt); put(out, &n, cap, "\n"); }
    else if (IS("voltage_min_design")) { put_u(out, &n, cap, b->volt_design); put(out, &n, cap, "\n"); }
    else if (IS("cycle_count")) { put_u(out, &n, cap, (u64k)b->cycles); put(out, &n, cap, "\n"); }
    else if (IS("technology")) { put(out, &n, cap, b->tech); put(out, &n, cap, "\n"); }
    else if (IS("model_name")) { put(out, &n, cap, b->model); put(out, &n, cap, "\n"); }
    else if (IS("manufacturer")) { put(out, &n, cap, b->maker); put(out, &n, cap, "\n"); }
    else if (IS("serial_number")) { put(out, &n, cap, b->serial); put(out, &n, cap, "\n"); }
    else if (IS("uevent")) {
        /* (what UPower and friends read) */
        put(out, &n, cap, "POWER_SUPPLY_NAME="); put(out, &n, cap, g_bat_name);
        put(out, &n, cap, "\nPOWER_SUPPLY_TYPE=Battery\nPOWER_SUPPLY_PRESENT="); put(out, &n, cap, b->present ? "1" : "0");
        if (b->present) {
            put(out, &n, cap, "\nPOWER_SUPPLY_STATUS="); put(out, &n, cap, b->status);
            put(out, &n, cap, "\nPOWER_SUPPLY_TECHNOLOGY="); put(out, &n, cap, b->tech);
            put(out, &n, cap, "\nPOWER_SUPPLY_CYCLE_COUNT="); put_u(out, &n, cap, (u64k)b->cycles);
            put(out, &n, cap, "\nPOWER_SUPPLY_VOLTAGE_MIN_DESIGN="); put_u(out, &n, cap, b->volt_design);
            put(out, &n, cap, "\nPOWER_SUPPLY_VOLTAGE_NOW="); put_u(out, &n, cap, b->volt);
            put(out, &n, cap, b->mah ? "\nPOWER_SUPPLY_CURRENT_NOW=" : "\nPOWER_SUPPLY_POWER_NOW="); put_u(out, &n, cap, b->rate);
            put(out, &n, cap, b->mah ? "\nPOWER_SUPPLY_CHARGE_FULL_DESIGN=" : "\nPOWER_SUPPLY_ENERGY_FULL_DESIGN="); put_u(out, &n, cap, b->design);
            put(out, &n, cap, b->mah ? "\nPOWER_SUPPLY_CHARGE_FULL=" : "\nPOWER_SUPPLY_ENERGY_FULL="); put_u(out, &n, cap, b->full);
            put(out, &n, cap, b->mah ? "\nPOWER_SUPPLY_CHARGE_NOW=" : "\nPOWER_SUPPLY_ENERGY_NOW="); put_u(out, &n, cap, b->now);
            put(out, &n, cap, "\nPOWER_SUPPLY_CAPACITY="); put_u(out, &n, cap, (u64k)b->capacity);
            put(out, &n, cap, "\nPOWER_SUPPLY_CAPACITY_LEVEL="); put(out, &n, cap, b->level);
            put(out, &n, cap, "\nPOWER_SUPPLY_MODEL_NAME="); put(out, &n, cap, b->model);
            put(out, &n, cap, "\nPOWER_SUPPLY_MANUFACTURER="); put(out, &n, cap, b->maker);
        }
        put(out, &n, cap, "\n");
    }
    else return -1;
    #undef IS
    return n;
}
/* the supplies' names, for the directory: "BAT0", "AC0" (empty: none) */
const char *acpi_ps_name(int i) { return i == 0 ? g_bat_name : i == 1 ? g_ac_name : ""; }

/* /proc/acpi/button/lid/<name>/state; -1: no lid */
int acpi_lid_state(char *out, int cap)
{
    if (!g_lid_node || g_lid_open < 0) return -1;
    int n = 0;
    put(out, &n, cap, g_lid_open ? "state:      open\n" : "state:      closed\n");
    return n;
}
const char *acpi_lid_name(void) { return g_lid_node ? g_lid_name : ""; }

/* ---- the brightness keys ---------------------------------------------- */

static int g_brightness_from_ec;
static void brightness_step(int up);
/* an EC query just run (wynland_ec.c): on this firmware 0x0E is the
   brightness down key, 0x0F up (_Q0E/_Q0F -> BRTN 0x87/0x86) */
void wyn_power_ec_query(unsigned int q)
{
    if (!g_brightness_from_ec) return;
    if (q == 0x0E) brightness_step(0);
    else if (q == 0x0F) brightness_step(1);
}
static void brightness_step(int up)
{
    unsigned int mx = i915_backlight_max();
    if (!mx) return;
    unsigned int v = i915_backlight_get(), st = mx / 16 ? mx / 16 : 1;
    v = up ? (v + st > mx ? mx : v + st) : (v > st ? v - st : 0);
    i915_backlight_set(v);
    event(up ? "video/brightnessup" : "video/brightnessdown", up ? "BRTUP" : "BRTDN", up ? "00000086" : "00000087", "00000000");
}

/* ---- ASUS (ATKD, its WMI): hotkeys, the fan/power policy --------------- */

#define ASUS_INIT  0x54494E49u      /* "INIT" */
#define ASUS_DSTS  0x53545344u      /* "DSTS": a device's state */
#define ASUS_DEVS  0x53564544u      /* "DEVS": set it */
#define ASUS_THERMAL_POLICY       0x00120075u
#define ASUS_THERMAL_POLICY_VIVO  0x00110019u
static unsigned int g_policy_dev;   /* 0: none; one of the two */

/* ATKD.WMNB(0, method, Buffer { arg0, arg1 }) */
static int asus_call(unsigned int method, unsigned int a0, unsigned int a1, uacpi_u64 *ret)
{
    if (!g_atkd) return 0;
    unsigned char buf[8] = { (unsigned char)a0, (unsigned char)(a0 >> 8), (unsigned char)(a0 >> 16), (unsigned char)(a0 >> 24),
                             (unsigned char)a1, (unsigned char)(a1 >> 8), (unsigned char)(a1 >> 16), (unsigned char)(a1 >> 24) };
    uacpi_data_view dv = { .bytes = buf, .length = 8 };
    uacpi_object *args[3] = { uacpi_object_create_integer(0), uacpi_object_create_integer(method), uacpi_object_create_buffer(dv) };
    uacpi_object_array arr = { .objects = args, .count = 3 };
    uacpi_u64 v = 0;
    uacpi_status st = uacpi_eval_integer(g_atkd, "WMNB", &arr, &v);
    for (int i = 0; i < 3; i++) if (args[i]) uacpi_object_unref(args[i]);
    if (ret) *ret = v;
    return st == UACPI_STATUS_OK;
}

/* the hotkey's code: ATKD._WED(0xFF) after a Notify(ATKD, 0xFF) */
static void asus_event(void)
{
    uacpi_object *a = uacpi_object_create_integer(0xFF);
    uacpi_object_array arr = { .objects = &a, .count = 1 };
    uacpi_u64 code = 0;
    uacpi_status st = uacpi_eval_integer(g_atkd, "_WED", &arr, &code);
    uacpi_object_unref(a);
    if (st != UACPI_STATUS_OK) { say("ASUS: _WED: "); say(uacpi_status_to_string(st)); say("\n"); return; }
    char h[9]; hex8(h, code);
    event("hotkey", "ATKD", h, "00000000");
    /* asus-wmi's codes: 0x11..0x1F brightness up, 0x20..0x2E down;
       0x9D (Fn+F): the next fan/power profile */
    extern int acpi_platform_profile_next(void);
    if (code >= 0x11 && code <= 0x1F) brightness_step(1);
    else if (code >= 0x20 && code <= 0x2E) brightness_step(0);
    else if (code == 0x9D) acpi_platform_profile_next();
}

/* ---- the platform profile ---------------------------------------------- */

static int g_profile = 1;                /* 0 low-power, 1 balanced, 2 performance */
static const char *const g_profile_name[3] = { "low-power", "balanced", "performance" };
static int g_have_epp;

static int profile_apply(int p)
{
    /* the CPU: its energy/performance preference (as intel_pstate's power,
       balance_performance... -- here 192, 128, 0) */
    static const int epp[3] = { 192, 128, 0 };
    int ok = cpupower_set_epp(epp[p]) >= 0;
    /* ASUS: the firmware's policy (asus-wmi: 0 default, 1 overboost, 2
       silent; the Vivobook's: 0 default, 1 silent, 2 overboost) */
    if (g_policy_dev) {
        static const unsigned int std[3] = { 2, 0, 1 }, vivo[3] = { 1, 0, 2 };
        unsigned int v = g_policy_dev == ASUS_THERMAL_POLICY_VIVO ? vivo[p] : std[p];
        uacpi_u64 r = 0;
        if (asus_call(ASUS_DEVS, g_policy_dev, v, &r)) ok = 1;
        say("ASUS: thermal policy "); say_dec(v); say(" -> "); say_hex(r); say("\n");
    }
    if (!ok) return 0;
    g_profile = p;
    event("platform_profile", g_profile_name[p], 0, 0);
    return 1;
}
int acpi_platform_profile_get(char *out, int cap)
{
    if (!g_have_epp && !g_policy_dev) return -1;
    int n = 0; put(out, &n, cap, g_profile_name[g_profile]); put(out, &n, cap, "\n"); return n;
}
int acpi_platform_profile_choices(char *out, int cap)
{
    if (!g_have_epp && !g_policy_dev) return -1;
    int n = 0; put(out, &n, cap, "low-power balanced performance\n"); return n;
}
/* the work item: a write to the file comes from any thread, AML runs here */
static volatile int g_profile_want = -1;
static uacpi_handle g_profile_item;
static void profile_work(uacpi_handle ctx)
{
    (void)ctx;
    int p = __atomic_exchange_n(&g_profile_want, -1, __ATOMIC_ACQ_REL);
    if (p >= 0) profile_apply(p);
}
int acpi_platform_profile_set(const char *s, int len)
{
    while (len && (s[len - 1] == '\n' || s[len - 1] == ' ')) len--;
    for (int p = 0; p < 3; p++) {
        int k = slen(g_profile_name[p]);
        if (k != len) continue;
        int i = 0; while (i < k && s[i] == g_profile_name[p][i]) i++;
        if (i < k) continue;
        if (!g_have_epp && !g_policy_dev) return -1;
        __atomic_store_n(&g_profile_want, p, __ATOMIC_RELEASE);
        if (g_profile_item) uacpi_kernel_schedule_work(UACPI_WORK_NOTIFICATION, g_profile_item, profile_work, 0);
        return 0;
    }
    return -1;
}
int acpi_platform_profile_next(void)
{
    if (!g_have_epp && !g_policy_dev) return -1;
    return profile_apply((g_profile + 1) % 3) ? 0 : -1;
}

/* ---- Notify, from wynland_ec.c's handler (on the ACPI thread) ----------- */

static int has(uacpi_namespace_node *n, const char *m)
{
    uacpi_namespace_node *c = 0;
    return uacpi_namespace_node_find(n, m, &c) == UACPI_STATUS_OK && c;
}
void wyn_power_notify(uacpi_namespace_node *node, u64k value)
{
    char h[9]; hex8(h, value);
    if (node == g_bat_node && g_bat_node) {
        bat_refresh();
        event("battery", "PNP0C0A:00", h, g_bat_pub >= 0 && g_bat[g_bat_pub].present ? "00000001" : "00000000");
    } else if (node == g_ac_node && g_ac_node) {
        ac_refresh();
        event("ac_adapter", "ACPI0003:00", h, g_ac_online == 1 ? "00000001" : "00000000");
        bat_refresh();              /* (its status follows the charger) */
    } else if (node == g_lid_node && g_lid_node) {
        lid_refresh();
        event("button/lid", "LID", g_lid_open ? "open" : "close", 0);
    } else if (node == g_atkd && g_atkd && value == 0xFF) {
        asus_event();
    } else if ((value == 0x86 || value == 0x87) && has(node, "_BCM")) {
        brightness_step(value == 0x86);
    }
}
void wyn_power_button_event(void) { event("button/power", "PBTN", "00000080", "00000000"); }

/* ---- the firmware's tables, as /sys/firmware/acpi/tables/<SIG>[n] -------
   (Linux's: DSDT, FACP, SSDT1, SSDT2...: n counts from 1 among tables of
   one signature; the first has none). The DSDT is what acpidump/iasl read
   -- what a hotkey's or a method's AML really does. */
static int table_find(const char *name, uacpi_table *t)
{
    char sig[5];
    int i = 0;
    for (; i < 4 && name[i]; i++) sig[i] = name[i];
    if (i < 4) return 0;
    sig[4] = 0;
    unsigned int nth = 0;
    for (const char *p = name + 4; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        nth = nth * 10 + (unsigned int)(*p - '0');
    }
    if (name[4] && nth == 0) return 0;
    return uacpi_table_find_nth_by_signature(sig, nth ? nth - 1 : 0, t) == UACPI_STATUS_OK;
}
/* the table's size; -1: none such */
long long acpi_table_size(const char *name)
{
    uacpi_table t;
    if (!table_find(name, &t)) return -1;
    long long n = t.hdr->length;
    uacpi_table_unref(&t);
    return n;
}
/* its bytes from off; -1: none such */
int acpi_table_read(const char *name, u64k off, char *buf, int size)
{
    uacpi_table t;
    if (!table_find(name, &t)) return -1;
    u64k len = t.hdr->length;
    int n = 0;
    if (off < len) {
        n = (int)(len - off < (u64k)size ? len - off : (u64k)size);
        const char *src = (const char *)t.ptr + off;
        for (int i = 0; i < n; i++) buf[i] = src[i];
    }
    uacpi_table_unref(&t);
    return n;
}

/* ---- the start, and a look now and then -------------------------------- */

/* ASUS's WMI (ATKD): on unless asuswmi=0 in boot.cfg. (Once its bring-up
   seemed to take the ACPI thread with it; the DSDT's INIT only sets ATKP,
   and on the laptop it came back at once, twice -- each step is logged
   before it is made all the same.) */
static int g_asus_on;
void wyn_power_config(int asus) { g_asus_on = asus; }

/* The display's ACPI outputs (GFX0.DD01..DD1F): the OS reading their _ADR
   is what makes this firmware note the panel's (DIDX) -- its brightness
   keys (_Q0E/_Q0F -> BRTN) Notify the panel's output only then; Linux's
   and Windows' video drivers read them at start. */
static uacpi_iteration_decision video_child(void *u, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    int *n = u;
    uacpi_u64 a = 0;
    if (uacpi_eval_simple_integer(node, "_ADR", &a) == UACPI_STATUS_OK) (*n)++;
    return UACPI_ITERATION_DECISION_CONTINUE;
}
/* the devices with _DOD (the display's), gathered first; their outputs
   read after the walk, not inside it */
static uacpi_namespace_node *g_video[4];
static int g_nvideo;
static uacpi_iteration_decision video_dev(void *u, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)u; (void)depth;
    if (g_nvideo < 4 && has(node, "_DOD")) g_video[g_nvideo++] = node;
    return UACPI_ITERATION_DECISION_CONTINUE;
}
static void video_outputs(void)
{
    uacpi_namespace_for_each_child(uacpi_namespace_root(), video_dev, 0, UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, 0);
    for (int i = 0; i < g_nvideo; i++) {
        const uacpi_char *path = uacpi_namespace_node_generate_absolute_path(g_video[i]);
        say("ACPI: video "); say(path ? path : "?"); say(": reading its outputs' _ADR\n");
        if (path) uacpi_free_absolute_path(path);
        int n = 0;
        uacpi_namespace_for_each_child(g_video[i], video_child, 0, UACPI_OBJECT_DEVICE_BIT, 1, &n);
        say("ACPI: video: "); say_dec((u64k)n); say(" outputs");
        /* (the panel's output answers its _ADR with DIDX once noted: what
           the brightness keys' Notify needs) */
        uacpi_namespace_node *pn = 0;
        uacpi_u64 v = 0;
        if (uacpi_namespace_node_find(g_video[i], "DD1F", &pn) == UACPI_STATUS_OK && pn &&
            uacpi_eval_simple_integer(pn, "_ADR", &v) == UACPI_STATUS_OK) {
            say(", the panel's DD1F._ADR "); say_hex(v);
            /* 0x1F: the firmware does not know which output is the panel
               (a graphics driver fills that in its OpRegion: ours does not)
               -- its brightness keys (_Q0E/_Q0F -> BRTN) then Notify no one;
               taken here from the EC's query numbers instead */
            uacpi_namespace_node *b = 0;
            if (v == 0x1F && uacpi_namespace_node_find(0, "\\BRTN", &b) == UACPI_STATUS_OK && b) {
                g_brightness_from_ec = 1;
                say(" (brightness keys: taken from the EC's _Q0E/_Q0F)");
            }
        }
        say("\n");
    }
}

/* ASUS's WMI (ATKD): INIT (its ATKP = 1: from then on the hotkeys come as
   IANE(code) -> Notify(ATKD, 0xFF) -> _WED(0xFF)), then which fan/power
   policy it has. Each call said before it is made: one that never came
   back is named on the log. */
static uacpi_namespace_node *g_asus_node;
static volatile int g_asus_state;       /* 0 off, 1 on, -1 failed */
static void asus_bringup(void)
{
    if (!g_asus_node) return;
    g_atkd = g_asus_node;
    uacpi_u64 r = 0;
    say("ASUS: calling ATKD.WMNB(INIT)...\n");
    int ok = asus_call(ASUS_INIT, 0, 0, &r);
    say("ASUS: INIT "); say(ok ? "-> " : "failed"); if (ok) say_hex(r); say("\n");
    if (!ok) { g_atkd = 0; g_asus_state = -1; return; }
    const unsigned int devs[2] = { ASUS_THERMAL_POLICY, ASUS_THERMAL_POLICY_VIVO };
    for (int i = 0; i < 2; i++) {
        r = 0;
        say("ASUS: calling DSTS "); say_hex(devs[i]); say("...\n");
        ok = asus_call(ASUS_DSTS, devs[i], 0, &r);
        say("ASUS: DSTS "); say_hex(devs[i]); say(ok ? " -> " : " failed"); if (ok) say_hex(r); say("\n");
        /* (0xFFFFFFFE: no such device -- asus-wmi's UNSUPPORTED; bit 16 set there too) */
        if (ok && r != 0xFFFFFFFEull && (r & 0x10000) && !g_policy_dev) g_policy_dev = devs[i];
    }
    g_asus_state = 1;
    say("ASUS: on; fan/power policy "); if (g_policy_dev) say_hex(g_policy_dev); else say("none"); say("\n");
}
static uacpi_handle g_asus_item;
static void asus_work(uacpi_handle ctx) { (void)ctx; if (g_asus_state != 1) asus_bringup(); }
/* /sys/firmware/acpi/asus_wmi: "1" brings it up (on the ACPI thread) */
int acpi_asus_wmi_set(const char *s, int len)
{
    if (len < 1 || s[0] != '1' || !g_asus_node || !g_asus_item) return -1;
    uacpi_kernel_schedule_work(UACPI_WORK_NOTIFICATION, g_asus_item, asus_work, 0);
    return 0;
}
int acpi_asus_wmi_get(char *out, int cap)
{
    if (!g_asus_node) return -1;
    int n = 0;
    put(out, &n, cap, g_asus_state == 1 ? "on" : g_asus_state < 0 ? "failed" : "off");
    if (g_asus_state == 1 && g_policy_dev) { put(out, &n, cap, ", fan policy "); char h[9]; hex8(h, g_policy_dev); put(out, &n, cap, h); }
    put(out, &n, cap, "\n");
    return n;
}

static uacpi_iteration_decision first(void *out, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    uacpi_u32 sta = 0xF;
    uacpi_eval_sta(node, &sta);
    if (!(sta & 1) && !(sta & 8)) return UACPI_ITERATION_DECISION_CONTINUE;
    *(uacpi_namespace_node **)out = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

void wyn_power_start(void)
{
    uacpi_find_devices("PNP0C0A", first, &g_bat_node);
    uacpi_find_devices("ACPI0003", first, &g_ac_node);
    uacpi_find_devices("PNP0C0D", first, &g_lid_node);
    if (g_bat_node) node_name(g_bat_node, g_bat_name);
    if (g_ac_node) node_name(g_ac_node, g_ac_name);
    if (g_lid_node) node_name(g_lid_node, g_lid_name);
    ac_refresh();
    bat_refresh();
    lid_refresh();
    g_profile_item = uacpi_kernel_create_work_item();
    g_asus_item = uacpi_kernel_create_work_item();
    g_have_epp = cpupower_set_epp(128) >= 0;

    /* ASUS's WMI device (Linux's asus-nb-wmi): its INIT turns the hotkeys
       on; then which fan/power policy device answers (DSTS: bit 16 = there) */
    if (uacpi_namespace_node_find(0, "\\_SB_.ATKD", &g_atkd) != UACPI_STATUS_OK) g_atkd = 0;
    if (g_atkd && !has(g_atkd, "WMNB")) g_atkd = 0;
    g_asus_node = g_atkd;
    g_atkd = 0;                    /* (heard only once brought up) */
    video_outputs();
    if (g_asus_node && g_asus_on) asus_bringup();
    else if (g_asus_node) say("ASUS: ATKD there, left alone (asuswmi=0 in boot.cfg; 1 into /sys/firmware/acpi/asus_wmi brings it up)\n");
    say("ACPI: power: battery "); say(g_bat_name[0] ? g_bat_name : "none");
    say(", charger "); say(g_ac_name[0] ? g_ac_name : "none");
    say(", lid "); say(g_lid_name[0] ? g_lid_name : "none");
    say(", profiles: CPU "); say(g_have_epp ? "yes" : "no");
    say(", ASUS policy "); if (g_policy_dev) say_hex(g_policy_dev); else say("no");
    say("\n");
}

/* every 30 s (the ACPI thread's loop): the battery's charge moves without
   a Notify */
void wyn_power_poll(void)
{
    static u64k last;
    u64k now = sched_clock_ns();
    if (now - last < 30000000000ull) return;
    last = now;
    int p0 = g_bat_pub, cap0 = p0 >= 0 ? g_bat[p0].capacity : -1, ac0 = g_ac_online;
    char st0[16];
    copy(st0, p0 >= 0 ? g_bat[p0].status : "", sizeof st0);
    ac_refresh();
    bat_refresh();
    /* a change is an event too: the shell reads the files on events only
       (no process every half minute) */
    int p = g_bat_pub;
    if (p >= 0 && (g_bat[p].capacity != cap0 || !seq(g_bat[p].status, st0)))
        event("battery", "PNP0C0A:00", "00000080", g_bat[p].present ? "00000001" : "00000000");
    if (g_ac_online != ac0 && ac0 >= 0)
        event("ac_adapter", "ACPI0003:00", "00000080", g_ac_online == 1 ? "00000001" : "00000000");
}
