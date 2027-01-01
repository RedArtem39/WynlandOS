/*
 * WynlandOS - nvidia.ko: loading it
 */
#include "canopy.h"
#include <wynland/process.h>

bool nv_is_root(void)
{
    Thread *t = sched_current();
    return !t || !t->proc || (t->proc->uid == 0 && !t->proc->userns);
}

/* what the core calls and this directory does not have: a stub for each
   (tools/nvidia.sh makes them) names it here */
NORETURN void nv_missing(const char *name);
void nv_missing(const char *name) { nv_halt("the core called what is not done yet: ", name); }

static volatile int g_state;                          /* 1: the core started, -1: it did not */

static void start(void *arg)
{
    (void)arg;
    {
        NV_CORE();
        if (nv_sched_init() && rm_init_rm(NULL)) {
#ifdef NV_FAKE                                        /* tests/nvfake.c */
            extern void nv_fake(void);
            nv_fake();
#else
            nv_say("%d card(s) up", nv_probe());
            nvkms_start();                            /* (without it: no screen, the rest works) */
#endif
            g_state = nv_files() ? 1 : -1;
        } else {
            g_state = -1;
        }
    }
    nv_say(g_state > 0 ? "the core is up: %s" : "the core did not start: %s", pNVRM_ID);
    thread_exit();
}

int init_module(void)
{
    uint64_t t0 = timer_get_ms();
    if (!nv_thread(start, NULL)) return -12;
    while (!g_state && timer_get_ms() - t0 < 30000) sched_sleep_ms(10);
    nv_say("start: %d after %u ms", g_state, (NvU32)(timer_get_ms() - t0));
    return 0;                                         /* (never undone: the core has no way to be let go of whole) */
}
