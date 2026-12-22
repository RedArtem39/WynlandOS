/*
 * WynlandOS - the embedded controller (ACPI spec, ch. 12), and what the
 * firmware tells through it: the battery, the AC adapter, the lid.
 *
 * The EC is a small microcontroller on the laptop's board, reached through
 * two I/O ports (data 0x62, command/status 0x66, usually). The firmware's
 * AML reads and writes its registers through an EmbeddedControl operation
 * region -- the battery's charge, the lid, the fans -- so without this
 * handler _BST, _PSR, _LID fail. Its events (a key, the charger, a
 * battery level) come as the SCI_EVT bit and a GPE: a query (0x84) gives a
 * number, and the firmware's method _Qxx for it runs.
 *
 * The ports from the ECDT when there is one (early, as the spec means
 * it), else from the PNP0C09 device's _CRS. (drivers/acpi/uacpi/
 * wynland_glue.c: see the note there on why the kernel's headers are not
 * included.)
 */
#include <uacpi/kernel_api.h>
#include <uacpi/uacpi.h>
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/notify.h>
#include <uacpi/opregion.h>
#include <uacpi/tables.h>
#include <uacpi/utilities.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/status.h>

typedef unsigned long long u64k;
extern void serial_write_string(const char *s);
extern void uint_to_str(u64k v, char *b);
extern void uint_to_hex(u64k v, char *b);
extern u64k sched_clock_ns(void);
extern void sched_sleep_ms(u64k ms);

static void say(const char *s) { serial_write_string(s); }
static void say_dec(u64k v) { char b[24]; uint_to_str(v, b); serial_write_string(b); }
static void say_hex(u64k v) { char b[24]; uint_to_hex(v, b); serial_write_string(b); }

#define EC_OBF      0x01   /* output buffer full: a byte for us */
#define EC_IBF      0x02   /* input buffer full: the EC has not taken ours yet */
#define EC_SCI_EVT  0x20   /* an event waits: query it */
#define EC_RD       0x80
#define EC_WR       0x81
#define EC_QR       0x84

static uacpi_u16 g_data, g_cmd;
static uacpi_namespace_node *g_ec_node;
static int g_gpe = -1;
static volatile int g_ec_busy;
static int g_ec_timeouts;

static inline uacpi_u8 inb(uacpi_u16 p) { uacpi_u8 v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void outb(uacpi_u16 p, uacpi_u8 v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }

/* the EC answers in microseconds, a busy one in milliseconds: spin a
   little, then sleep between looks; 200 ms is a dead EC */
static _Bool ec_wait(_Bool for_obf)
{
    u64k t0 = sched_clock_ns();
    for (int n = 0;; n++) {
        uacpi_u8 s = inb(g_cmd);
        if (for_obf ? (s & EC_OBF) : !(s & EC_IBF)) return 1;
        u64k dt = sched_clock_ns() - t0;
        if (dt > 200000000ull) {
            if (g_ec_timeouts++ < 8) { say("EC: timeout, status "); say_hex(s); say("\n"); }
            return 0;
        }
        if (n > 200) sched_sleep_ms(1);
        else __asm__ volatile("pause");
    }
}

/* one transaction at a time (the region handler, a query) */
static void ec_lock(void) { while (__atomic_exchange_n(&g_ec_busy, 1, __ATOMIC_ACQUIRE)) sched_sleep_ms(1); }
static void ec_unlock(void) { __atomic_store_n(&g_ec_busy, 0, __ATOMIC_RELEASE); }

static _Bool ec_read(uacpi_u8 addr, uacpi_u8 *v)
{
    if (!ec_wait(0)) return 0;
    outb(g_cmd, EC_RD);
    if (!ec_wait(0)) return 0;
    outb(g_data, addr);
    if (!ec_wait(1)) return 0;
    *v = inb(g_data);
    return 1;
}
static _Bool ec_write(uacpi_u8 addr, uacpi_u8 v)
{
    if (!ec_wait(0)) return 0;
    outb(g_cmd, EC_WR);
    if (!ec_wait(0)) return 0;
    outb(g_data, addr);
    if (!ec_wait(0)) return 0;
    outb(g_data, v);
    return ec_wait(0);
}

static uacpi_status ec_region(uacpi_region_op op, uacpi_handle data)
{
    if (op == UACPI_REGION_OP_ATTACH || op == UACPI_REGION_OP_DETACH) return UACPI_STATUS_OK;
    if (op != UACPI_REGION_OP_READ && op != UACPI_REGION_OP_WRITE) return UACPI_STATUS_INVALID_ARGUMENT;
    uacpi_region_rw_data *rw = data;
    if (rw->offset + rw->byte_width > 256) return UACPI_STATUS_INVALID_ARGUMENT;
    _Bool ok = 1;
    ec_lock();
    if (op == UACPI_REGION_OP_READ) {
        uacpi_u64 v = 0;
        for (int i = 0; i < rw->byte_width && ok; i++) {
            uacpi_u8 b = 0;
            ok = ec_read((uacpi_u8)(rw->offset + i), &b);
            v |= (uacpi_u64)b << (8 * i);
        }
        rw->value = v;
    } else {
        for (int i = 0; i < rw->byte_width && ok; i++)
            ok = ec_write((uacpi_u8)(rw->offset + i), (uacpi_u8)(rw->value >> (8 * i)));
    }
    ec_unlock();
    return ok ? UACPI_STATUS_OK : UACPI_STATUS_HARDWARE_TIMEOUT;
}

/* an event: query its number, run _Qxx (deferred work: it may sleep) */
static volatile int g_query_queued;
static void ec_query_work(uacpi_handle ctx)
{
    (void)ctx;
    for (int round = 0; round < 32; round++) {
        if (!(inb(g_cmd) & EC_SCI_EVT)) break;
        uacpi_u8 q = 0;
        ec_lock();
        _Bool ok = ec_wait(0);
        if (ok) { outb(g_cmd, EC_QR); ok = ec_wait(1); }
        if (ok) q = inb(g_data);
        ec_unlock();
        if (!ok || !q) break;
        static const char hx[] = "0123456789ABCDEF";
        char m[5] = { '_', 'Q', hx[q >> 4], hx[q & 15], 0 };
        say("EC: event "); say(m); say("\n");
        uacpi_execute_simple(g_ec_node, m);
        extern void wyn_power_ec_query(unsigned int q);   /* wynland_power.c: the brightness keys */
        wyn_power_ec_query(q);
    }
    __atomic_store_n(&g_query_queued, 0, __ATOMIC_RELEASE);
}
static uacpi_handle g_query_item;
static uacpi_interrupt_ret ec_gpe(uacpi_handle ctx, uacpi_namespace_node *dev, uacpi_u16 idx)
{
    (void)ctx; (void)dev; (void)idx;
    if ((inb(g_cmd) & EC_SCI_EVT) && !__atomic_exchange_n(&g_query_queued, 1, __ATOMIC_ACQ_REL))
        uacpi_kernel_schedule_work(UACPI_WORK_NOTIFICATION, g_query_item, ec_query_work, 0);
    return UACPI_INTERRUPT_HANDLED | UACPI_GPE_REENABLE;
}

/* the EC device's ports from _CRS: the data port first, then command */
static uacpi_iteration_decision crs_port(void *user, uacpi_resource *r)
{
    int *n = user;
    uacpi_u16 port;
    if (r->type == UACPI_RESOURCE_TYPE_IO) port = r->io.minimum;
    else if (r->type == UACPI_RESOURCE_TYPE_FIXED_IO) port = r->fixed_io.address;
    else return UACPI_ITERATION_DECISION_CONTINUE;
    if (*n == 0) g_data = port; else if (*n == 1) g_cmd = port;
    return ++*n >= 2 ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}
static uacpi_iteration_decision find_ec(void *user, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)user; (void)depth;
    uacpi_u32 sta = 0;
    if (uacpi_eval_sta(node, &sta) == UACPI_STATUS_OK && !(sta & 1)) return UACPI_ITERATION_DECISION_CONTINUE;
    int n = 0;
    uacpi_for_each_device_resource(node, "_CRS", crs_port, &n);
    if (n < 2) return UACPI_ITERATION_DECISION_CONTINUE;
    g_ec_node = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

/* after the namespace is loaded, before it is initialised: _INI and _REG
   methods already read the EC */
void wyn_ec_after_load(void)
{
    uacpi_table t;
    const char *from = "ECDT";
    if (uacpi_table_find_by_signature("ECDT", &t) == UACPI_STATUS_OK) {
        struct acpi_ecdt *e = t.ptr;
        g_cmd = (uacpi_u16)e->ec_control.address;
        g_data = (uacpi_u16)e->ec_data.address;
        g_gpe = e->gpe_bit;
        if (uacpi_namespace_node_find(0, e->ec_id, &g_ec_node) != UACPI_STATUS_OK) g_ec_node = 0;
        if (!g_ec_node) say("EC: the ECDT's device not in the namespace: "), say(e->ec_id), say("\n");
    }
    if (!g_ec_node) {
        from = "PNP0C09";
        g_data = g_cmd = 0;
        uacpi_find_devices("PNP0C09", find_ec, 0);
    }
    if (!g_ec_node || !g_data || !g_cmd) { say("EC: none\n"); g_ec_node = 0; return; }
    if (g_gpe < 0) {
        uacpi_u64 v;
        if (uacpi_eval_simple_integer(g_ec_node, "_GPE", &v) == UACPI_STATUS_OK) g_gpe = (int)v;
    }
    const char *path = uacpi_namespace_node_generate_absolute_path(g_ec_node);
    say("EC: "); say(path ? path : "?"); say(" (from the "); say(from); say("), data ");
    say_hex(g_data); say(", command "); say_hex(g_cmd); say(", GPE ");
    if (g_gpe >= 0) say_dec((u64k)g_gpe); else say("none");
    say(", status "); say_hex(inb(g_cmd)); say("\n");
    if (path) uacpi_free_absolute_path(path);
    uacpi_status st = uacpi_install_address_space_handler(g_ec_node, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER, ec_region, 0);
    if (st != UACPI_STATUS_OK) { say("EC: the region handler: "); say(uacpi_status_to_string(st)); say("\n"); }
}

/* ---- events, and what the firmware says ------------------------------- */

extern void wyn_power_notify(uacpi_namespace_node *node, u64k value);   /* wynland_power.c */
extern void wyn_power_button_event(void);
static uacpi_status on_notify(uacpi_handle ctx, uacpi_namespace_node *node, uacpi_u64 value)
{
    (void)ctx;
    wyn_power_notify(node, value);
    const uacpi_char *path = uacpi_namespace_node_generate_absolute_path(node);
    say("ACPI: Notify("); say(path ? path : "?"); say(", "); say_hex(value); say(")\n");
    if (path) uacpi_free_absolute_path(path);
    return UACPI_STATUS_OK;
}
/* The power button: the system turns off, as `poweroff` does it (what a
   live stick keeps is saved first: apps/power). Before uACPI the firmware
   did it itself; with ACPI on (SCI_EN) the button is the system's, and a
   press that only went to the log left the machine half there. A second
   press while it goes down does nothing (the stick may still be saving),
   the third, 5 s or more after the first, turns it off by force: what
   `poweroff` waits for may be stuck. (The kernel stuck so that not even
   this thread runs: kernel/stallwatch.c, button_watch_tick().) */
extern void *process_spawn(const char *path, const char **argv, unsigned int uid);
static uacpi_handle g_button_item;
static volatile int g_powering_off;
static void power_button_work(uacpi_handle ctx)
{
    (void)ctx;
    static const char *argv[] = { "/usr/sbin/poweroff", 0 };
    say("ACPI: power button: turning off\n");
    wyn_power_button_event();
    if (!process_spawn("/usr/sbin/poweroff", argv, 0)) {
        say("ACPI: power button: could not start poweroff\n");
        __atomic_store_n(&g_powering_off, 0, __ATOMIC_RELEASE);
    }
}
static uacpi_interrupt_ret on_power_button(uacpi_handle ctx)
{
    (void)ctx;
    say("ACPI: power button\n");
    extern void emergency_off(const char *why);
    static u64k first;
    static int n;
    u64k now = sched_clock_ns();
    if (!g_powering_off) { first = now; n = 0; }
    if (++n >= 3 && now - first > 5000000000ull) emergency_off("the power button, the third press: poweroff does not finish");
    if (g_button_item && !__atomic_exchange_n(&g_powering_off, 1, __ATOMIC_ACQ_REL))
        uacpi_kernel_schedule_work(UACPI_WORK_NOTIFICATION, g_button_item, power_button_work, 0);
    return UACPI_INTERRUPT_HANDLED;
}

/* after the namespace's initialisation: the EC's GPE, the notifications */
void wyn_ec_after_init(void)
{
    uacpi_install_notify_handler(uacpi_namespace_root(), on_notify, 0);
    g_button_item = uacpi_kernel_create_work_item();
    uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_POWER_BUTTON, on_power_button, 0);
    if (!g_ec_node || g_gpe < 0) return;
    g_query_item = uacpi_kernel_create_work_item();
    uacpi_status st = uacpi_install_gpe_handler(0, (uacpi_u16)g_gpe, UACPI_GPE_TRIGGERING_EDGE, ec_gpe, 0);
    if (st != UACPI_STATUS_OK) { say("EC: the GPE handler: "); say(uacpi_status_to_string(st)); say("\n"); return; }
    /* a GPE with no _Lxx/_Exx method of its own (the EC's) is not enabled
       by uACPI: without this the laptop's lid and charger were never heard */
    st = uacpi_enable_gpe(0, (uacpi_u16)g_gpe);
    if (st != UACPI_STATUS_OK) { say("EC: enabling the GPE: "); say(uacpi_status_to_string(st)); say("\n"); }
    /* an event already waiting would never raise the GPE again */
    if (inb(g_cmd) & EC_SCI_EVT) ec_gpe(0, 0, 0);
}

static void say_int(uacpi_object *o)
{
    uacpi_u64 v;
    if (uacpi_object_get_integer(o, &v) != UACPI_STATUS_OK) { say("?"); return; }
    if (v == 0xFFFFFFFFull) say("unknown"); else say_dec(v);
}
static void say_str(uacpi_object *o)
{
    uacpi_data_view d;
    if (uacpi_object_get_string_or_buffer(o, &d) != UACPI_STATUS_OK || !d.length) return;
    char b[40]; uacpi_size n = 0;
    for (uacpi_size i = 0; i < d.length && n < sizeof b - 1 && d.const_bytes[i]; i++) b[n++] = (char)d.const_bytes[i];
    b[n] = 0;
    say(b);
}

static uacpi_iteration_decision show_battery(void *u, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)u; (void)depth;
    uacpi_u32 sta = 0;
    uacpi_eval_sta(node, &sta);
    const uacpi_char *path = uacpi_namespace_node_generate_absolute_path(node);
    say("BAT: "); say(path ? path : "?");
    if (path) uacpi_free_absolute_path(path);
    if (!(sta & 0x10)) { say(": no battery in it (_STA "); say_hex(sta); say(")\n"); return UACPI_ITERATION_DECISION_CONTINUE; }
    /* _BIX (ACPI 4+): a revision first, so its fields sit one further */
    uacpi_object *o = 0;
    uacpi_object_array a;
    int base = 1;
    if (uacpi_eval_simple_package(node, "_BIX", &o) != UACPI_STATUS_OK) {
        base = 0;
        if (uacpi_eval_simple_package(node, "_BIF", &o) != UACPI_STATUS_OK) o = 0;
    }
    if (o && uacpi_object_get_package(o, &a) == UACPI_STATUS_OK && a.count >= (uacpi_size)base + 13) {
        say(base ? " _BIX" : " _BIF");
        say(": unit "); say_int(a.objects[base + 0]);
        say(", design "); say_int(a.objects[base + 1]);
        say(", last full "); say_int(a.objects[base + 2]);
        say(", design V "); say_int(a.objects[base + 4]);
        if (base) { say(", cycles "); say_int(a.objects[8]); }
        int m = base ? 16 : 9;
        if ((uacpi_size)m + 3 < a.count) {
            say(", model "); say_str(a.objects[m]);
            say(", serial "); say_str(a.objects[m + 1]);
            say(", type "); say_str(a.objects[m + 2]);
            say(", maker "); say_str(a.objects[m + 3]);
        }
    } else {
        say(" (no _BIX/_BIF)");
    }
    if (o) uacpi_object_unref(o);
    o = 0;
    if (uacpi_eval_simple_package(node, "_BST", &o) == UACPI_STATUS_OK &&
        uacpi_object_get_package(o, &a) == UACPI_STATUS_OK && a.count >= 4) {
        uacpi_u64 st = 0;
        uacpi_object_get_integer(a.objects[0], &st);
        say("; _BST: "); say(st & 1 ? "discharging" : st & 2 ? "charging" : "idle");
        if (st & 4) say(", critical");
        say(", rate "); say_int(a.objects[1]);
        say(", remaining "); say_int(a.objects[2]);
        say(", V "); say_int(a.objects[3]);
    } else {
        say("; _BST failed");
    }
    if (o) uacpi_object_unref(o);
    say("\n");
    return UACPI_ITERATION_DECISION_CONTINUE;
}
static uacpi_iteration_decision show_int(void *what, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    const char *method = what;
    uacpi_u64 v;
    const uacpi_char *path = uacpi_namespace_node_generate_absolute_path(node);
    say(method[1] == 'P' ? "AC: " : "LID: "); say(path ? path : "?"); say(" "); say(method);
    if (path) uacpi_free_absolute_path(path);
    if (uacpi_eval_simple_integer(node, method, &v) == UACPI_STATUS_OK) {
        say(" = "); say_dec(v);
        say(method[1] == 'P' ? (v ? " (plugged in)" : " (on battery)") : (v ? " (open)" : " (closed)"));
    } else {
        say(" failed");
    }
    say("\n");
    return UACPI_ITERATION_DECISION_CONTINUE;
}

/* on the log: the battery, the charger, the lid -- what the firmware says
   through the EC */
void wyn_power_report(void)
{
    uacpi_find_devices("PNP0C0A", show_battery, 0);
    uacpi_find_devices("ACPI0003", show_int, (void *)"_PSR");
    uacpi_find_devices("PNP0C0D", show_int, (void *)"_LID");
}
