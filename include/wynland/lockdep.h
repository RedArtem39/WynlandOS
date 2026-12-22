/*
 * WynlandOS - The locks' order, checked as it runs
 * ================================================
 * Every "B taken while A is held" is remembered by the locks' names. A
 * chain that closes a circle (A before B here, B before A elsewhere) is a
 * deadlock waiting for its moment: it is reported on the serial log the
 * first time both orders have been seen, not when two threads happen to
 * meet. Also reported: a sleep with a spinlock held.
 *
 * boot.cfg "lockdep=1" (the autotests turn it on too). Off, a lock costs
 * one test of a flag more.
 *
 * lockdep_enter()/lockdep_leave() name a lock that is not there yet: the
 * page fault handler and the calls that change an address space say
 * "memory", as the lock that will take the big kernel lock's place there --
 * a bad order around it shows before the lock exists.
 */
#pragma once
#include <wynland/types.h>

#define LOCKDEP_HELD 12

extern bool g_lockdep;
void lockdep_start(void);
/* spin: held by the core (a spinlock); else by the thread. tried: a
   trylock -- it cannot wait, so it makes no order. ip: who takes it */
void lockdep_take(const char *name, bool spin, bool tried, void *ip);
void lockdep_drop(const char *name, bool spin);
/* about to sleep (or to wait for the big kernel lock): no spinlock may be
   held but the one let go on the way (NULL: none) */
void lockdep_sleep(const char *but);

static inline void lockdep_enter(const char *n) { if (__builtin_expect(g_lockdep, 0)) lockdep_take(n, false, false, __builtin_return_address(0)); }
static inline void lockdep_leave(const char *n) { if (__builtin_expect(g_lockdep, 0)) lockdep_drop(n, false); }
