/*
 * WynlandOS - paths in the kernel: buffers and kept strings (kernel/path.c).
 */
#pragma once

#include <wynland/types.h>

/* A path as programs may give it, with its end (Linux's PATH_MAX) */
#ifndef MAX_PATH
#define MAX_PATH 4096
#endif

/* PATH_BUF(name);  a char *name of MAX_PATH bytes, given back at the end of
   the block. (Arrays on the kernel stack would fill it: rename() has six.)
   Not zeroed. sizeof(name) is a pointer's: say MAX_PATH. */
char *path_get(void);                 /* waits for memory: never NULL */
void  path_put(char *p);
static inline void path_put_at(char **p) { path_put(*p); }
#define PATH_BUF(name) char *name __attribute__((cleanup(path_put_at))) = path_get()

/* A string several objects keep (an open file's path, a working directory):
   counted, never changed once made. */
typedef struct KStr { uint32_t refs, len; char s[]; } KStr;
KStr *kstr_new(const char *s, uint32_t len);      /* one reference; NULL: no memory */
KStr *kstr_get(KStr *k);                          /* NULL stays NULL */
void  kstr_put(KStr *k);

/* A place others read while its owner changes it (Process.cwd, exe, args) */
KStr *kstr_read(KStr **slot);                     /* a reference of the caller's, or NULL */
void  kstr_set(KStr **slot, KStr *k);             /* takes over the caller's reference */
