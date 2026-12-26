/*
 * WynlandOS - Safe user-memory access helpers
 * ============================================================
 * The syscall dispatcher runs with the calling process's own page
 * tables still loaded (CR3 unchanged across a syscall), so every
 * `(char *)a2`-style cast in kernel/syscall.c used to dereference a
 * user-supplied address directly at CPL0 with no validation: an
 * unmapped address panics the kernel, and a mapped *kernel* address
 * (the direct map of RAM, a page table page, etc.) lets a process read
 * or corrupt kernel memory outright.
 *
 * These helpers are the single choke point that closes that hole.
 * They validate a user range page-by-page (rejecting unmapped pages,
 * kernel/shared mappings, overflowing address+length, non-canonical
 * addresses, and writes to read-only pages) before ever touching it,
 * and return -EFAULT instead of letting a bad pointer fault the
 * kernel.
 */
#pragma once

#include <wynland/types.h>
#include <wynland/vmm.h>

#define UACCESS_READ  0x1
#define UACCESS_WRITE 0x2

/* Copies `len` bytes from the current process's user address `usrc`
   into the kernel buffer `kdst`. Returns 0 on success, -EFAULT if any
   page in the range fails validation (nothing is copied in that
   case). */
int copy_from_user(void *kdst, const void *usrc, uint64_t len);

/* Copies `len` bytes from the kernel buffer `ksrc` to the current
   process's user address `udst`. Any COW page the range touches is
   resolved (duplicated, or reclaimed outright if this process is the
   last owner -- same logic as the page-fault handler's COW path, see
   vmm_resolve_cow_page()) before the write, so the copy can never
   land on a frame still shared with another process. Returns 0 on
   success, -EFAULT if any page in the range fails validation (nothing
   is copied in that case). */
int copy_to_user(void *udst, const void *ksrc, uint64_t len);

/* For code called with a kernel buffer or a (checked) user one, told apart
   by the address: a user one through the faulting copy, so that a page
   unmapped since the check is -EFAULT and not a kernel crash. */
int copy_out_any(void *dst, const void *ksrc, uint64_t len);
int copy_in_any(void *kdst, const void *src, uint64_t len);

/* For a caller that then copies with copy_to_user() and
   copy_from_user(): is it memory the process may write (read)? Lazy pages
   are brought in. No lock is left held, and nothing keeps the memory there. */
bool user_probe_write(uint64_t addr, uint64_t len);
bool user_probe_read(uint64_t addr, uint64_t len);

/* Copies at most `maxlen`-1 bytes from a NUL-terminated user string at
   `usrc` into `dst`, always leaving `dst` NUL-terminated somewhere
   within the first `maxlen` bytes. Validates one page at a time as it
   advances (a string shorter than `maxlen` never touches pages past
   its own NUL). Returns the string length excluding the NUL on
   success, -EFAULT if it reaches an invalid page before finding one,
   or -ENAMETOOLONG if no NUL appears within maxlen-1 bytes. */
int64_t strncpy_from_user(char *dst, const void *usrc, uint64_t maxlen);
