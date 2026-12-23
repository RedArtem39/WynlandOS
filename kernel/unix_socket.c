/*
 * WynlandOS - AF_UNIX sockets (stream, seqpacket, datagram) with
 * SCM_RIGHTS fd passing.
 *
 * Each socket is a slot in g_usock[]; fds reference it through a VfsFile
 * wrapper (first_cluster = USOCK_FD, current_cluster = slot) and the slot
 * counts those wrappers (see include/wynland/kfile.h). The last close
 * tears the socket down: the peer is detached (its reads see EOF, its
 * writes EPIPE), queued messages are dropped -- closing any fds still in
 * flight inside them -- and a bound name is released.
 *
 * Data lives in a per-socket receive queue of messages. A sender appends
 * to its PEER's queue; one message carries the bytes of one send (stream
 * sends may be merged into the tail message when neither carries fds) and
 * the fds passed with it. Stream reads cross message boundaries, except
 * that a message carrying fds is never merged into bytes already read
 * (Linux does the same, so each fd batch arrives with the byte it was
 * sent with). Seqpacket/datagram reads return exactly one message.
 *
 * Locking: every socket's state is under g_usock_lock (one lock for all:
 * a send touches two sockets). Sends and receives run outside the big
 * kernel lock (kernel/syscall.c), so nothing under g_usock_lock touches
 * user memory (a copy may fault and sleep): a send fills its message
 * before taking the lock, a receive copies out of the queue into a kernel
 * buffer and on to the user after letting go. Blocking waits let go of
 * the lock once parked (waitqueue_wait_locked()). What needs the big lock
 * -- closing an fd still in flight, a socket file's inode -- is collected
 * under g_usock_lock and done after it (Reap), taking the big lock then.
 * Order: g_usock_lock -> wait queues -> scheduler; -> heap -> pmm.
 *
 * Every blocking entry point holds its own temporary reference so a
 * concurrent close() of the fd from another thread can't free the slot
 * out from under the sleeper.
 *
 * Wake-ups: each socket has ONE wait queue, woken for anything that can
 * change its poll state -- data arriving in its queue, its peer consuming
 * data (room to write again), a peer disappearing, a pending connection
 * for a listener.
 */
#include <wynland/types.h>
#include <wynland/heap.h>
#include <wynland/sched.h>
#include <wynland/process.h>
#include <wynland/signal.h>
#include <wynland/kfile.h>
#include <wynland/unix_socket.h>
#include <wynland/sandbox.h>
#include <wynland/vfs.h>
#include <wynland/spinlock.h>
#include <wynland/smp.h>
#include <wynland/usercopy.h>

extern uint64_t timer_get_ms(void);

#define USOCK_SLOTS     4096           /* Chromium: several per process */
#define USOCK_RCVBUF    (208 * 1024)   /* Linux's default net.core.rmem_default */
#define USOCK_BACKLOG   64
#define USOCK_NAME_MAX  108            /* sizeof(sun_path) */
#define UMSG_MIN_CAP    512
/* Queued messages per socket, whatever their size: rx_bytes counts only
   payload, so a flood of empty or 1-byte messages (each a UMsg plus
   UMSG_MIN_CAP of kernel heap) used to be unbounded and could exhaust the
   kernel heap for the whole system. */
#define USOCK_MAX_MSGS  1024
/* a stream send is copied in from the user this much at a time */
#define USOCK_STAGE     (64 * 1024)
/* the most one receive copies out (a whole datagram fits: > USOCK_RCVBUF) */
#define USOCK_RECV_MAX  (256 * 1024)

#define EAGAIN      11
#define ENOMEM      12
#define EFAULT      14
#define EINVAL      22
#define ENFILE      23
#define EPIPE       32
#define ENOENT       2
#define ENOTSOCK    88
#define EDESTADDRREQ 89
#define EMSGSIZE    90
#define EOPNOTSUPP  95
#define EADDRINUSE  98
#define ECONNRESET 104
#define EISCONN    106
#define ENOTCONN   107
#define ECONNREFUSED 111

enum { US_UNCONNECTED, US_LISTENING, US_CONNECTED };

typedef struct UMsg {
    struct UMsg *next;
    uint32_t len;          /* bytes of data held */
    uint32_t off;          /* bytes already consumed (stream) */
    uint32_t cap;          /* allocated data capacity */
    uint32_t nfds;
    VfsFile **fds;         /* of their own memory: few messages carry any */
    struct UCred scred;    /* the sender's, when it was sent (SO_PASSCRED) */
    uint16_t src_len;      /* datagram sender's bound name, for recvfrom */
    char     src[USOCK_NAME_MAX];
    uint8_t  data[];
} UMsg;

typedef struct USock {
    int      idx;
    int      type;
    int      state;
    int      refs;          /* VfsFile wrappers + temporary op references */
    int      backlog;
    struct USock *peer;
    bool     was_connected; /* peer went away (EOF/EPIPE rather than ENOTCONN) */
    bool     rd_shut;       /* shutdown(SHUT_RD) by us, or peer shut writing */
    bool     wr_shut;       /* shutdown(SHUT_WR) by us */
    bool     peer_wr_shut;  /* peer did shutdown(SHUT_WR): EOF after the queue */
    UMsg    *rx_head, *rx_tail;
    uint32_t rx_bytes;
    uint32_t rx_msgs;       /* messages queued (bounded by USOCK_MAX_MSGS) */
    struct USock *pend[USOCK_BACKLOG]; /* server ends waiting in accept() */
    int      npend;
    bool     bound;
    uint16_t name_len;
    uint32_t scope;                /* whose name it is: name_scope() */
    bool pinned;                   /* holds its socket file's inode */
    char     name[USOCK_NAME_MAX];
    struct UCred cred;       /* creator's */
    struct UCred peer_cred;  /* peer's, captured at connect/socketpair time */
    bool     passcred;       /* SO_PASSCRED: recvmsg() hands out SCM_CREDENTIALS */
    struct UCred last_cred;  /* the sender of what the last recv took */
    WaitQueue wq;
    struct USock *reap_next; /* on a Reap list, freed after the lock */
} USock;

static USock *g_usock[USOCK_SLOTS];
static Spinlock g_usock_lock = SPINLOCK_INIT("unix sockets");

static inline uint64_t ulock(void) { return spin_lock_irqsave(&g_usock_lock); }
static inline void uunlock(uint64_t f) { spin_unlock_irqrestore(&g_usock_lock, f); }

/* ---- what is freed after the lock ------------------------------------- */

typedef struct Reap {
    UMsg    *msgs;                       /* dropped messages (their fds closed) */
    USock   *socks;                      /* destroyed sockets */
    VfsFile *fds[USOCK_MAX_MSG_FDS];     /* fds received with nowhere to go */
    uint32_t nfds;
} Reap;

static void reap_msg(Reap *r, UMsg *m) { m->next = r->msgs; r->msgs = m; }

/* g_usock_lock NOT held. Closing an fd (any kind of file) and an inode
   are the big lock's: taken first when there is any of that. */
static void reap_finish(Reap *r) {
    bool big = r->nfds > 0;
    for (UMsg *m = r->msgs; m && !big; m = m->next) if (m->nfds) big = true;
    for (USock *s = r->socks; s && !big; s = s->reap_next) if (s->pinned) big = true;
    if (big) bkl_lock();   /* kept until the syscall ends */
    for (uint32_t i = 0; i < r->nfds; i++) kfile_close(r->fds[i]);
    r->nfds = 0;
    while (r->msgs) {
        UMsg *m = r->msgs;
        r->msgs = m->next;
        for (uint32_t i = 0; i < m->nfds; i++) if (m->fds[i]) kfile_close(m->fds[i]);
        if (m->fds) kfree(m->fds);
        kfree(m);
    }
    while (r->socks) {
        USock *s = r->socks;
        r->socks = s->reap_next;
        if (s->pinned) {
            extern void ext2_unpin_inode(uint32_t inum);
            ext2_unpin_inode(s->scope);
        }
        kfree(s);
    }
}

/* ---------------------------------------------------------------- */

static void kmemcpy(void *d, const void *s, uint64_t n) { memcpy(d, s, (size_t)n); }

static struct UCred current_cred(void) {
    Process *p = sched_current()->proc;
    struct UCred c;
    c.pid = (int32_t)p->pid;
    c.uid = p->uid;
    c.gid = p->gid;
    return c;
}

/* a signal that will be delivered is pending: the wait ends with -EINTR
   (SA_RESTART restarts it after the handler). Only SIGKILL ended them:
   timeout's SIGTERM left a process asleep in recvmsg() for good. */
static bool usock_interrupted(void) {
    /* only a signal that will do something (a handler, or kill): ending a
       recv() with EINTR for an ignored one broke Wayland clients (the
       login screen took no keys) */
    return signal_actionable(sched_current());
}

static USock *slot(int idx) {
    if (idx < 0 || idx >= USOCK_SLOTS) return NULL;
    return g_usock[idx];
}

/* g_usock_lock held (the heap's lock nests inside it) */
static USock *usock_alloc(int type, struct UCred cred) {
    for (int i = 0; i < USOCK_SLOTS; i++) {
        if (g_usock[i]) continue;
        USock *s = (USock *)kmalloc(sizeof(USock));
        if (!s) return NULL;
        memset(s, 0, sizeof(USock));
        s->idx = i;
        s->type = type;
        s->state = US_UNCONNECTED;
        s->cred = cred;
        g_usock[i] = s;
        return s;
    }
    return NULL;
}

WaitQueue g_poll_any_wq;

static void wake(USock *s) {
    if (s) waitqueue_wake_all(&s->wq);
    waitqueue_wake_all(&g_poll_any_wq);
}

/* Detach s from its peer: the peer sees EOF / EPIPE from now on. */
static void disconnect(USock *s) {
    USock *p = s->peer;
    if (!p) return;
    s->peer = NULL;
    if (p->peer == s) {
        p->peer = NULL;
        p->was_connected = true;
        wake(p);
    }
}

static void drop_queue(USock *s, Reap *r) {
    UMsg *m = s->rx_head;
    s->rx_head = s->rx_tail = NULL;
    s->rx_msgs = 0;
    s->rx_bytes = 0;
    while (m) { UMsg *n = m->next; reap_msg(r, m); m = n; }
}

/* g_usock_lock held; the memory (and its fds, its inode) goes in r */
static void usock_destroy(USock *s, Reap *r) {
    g_usock[s->idx] = NULL;
    disconnect(s);
    /* A datagram socket connect()ed to s points at it one-directionally
       (s->peer doesn't point back): clear those too. */
    for (int i = 0; i < USOCK_SLOTS; i++) {
        USock *o = g_usock[i];
        if (o && o->peer == s) {
            o->peer = NULL;
            o->was_connected = true;
            wake(o);
        }
    }
    /* Connections nobody accepted yet: their clients see EOF/ECONNRESET. */
    for (int i = 0; i < s->npend; i++) {
        USock *c = s->pend[i];
        disconnect(c);
        drop_queue(c, r);
        g_usock[c->idx] = NULL;
        c->pinned = false;
        c->reap_next = r->socks;
        r->socks = c;
    }
    s->npend = 0;
    drop_queue(s, r);
    wake(s); /* anyone still parked here holds a ref -- can't happen, but harmless */
    s->reap_next = r->socks;
    r->socks = s;
}

static void unref_locked(USock *s, Reap *r) {
    if (--s->refs <= 0) usock_destroy(s, r);
}

void usock_ref(int idx) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    if (s) s->refs++;
    uunlock(f);
}

void usock_unref(int idx) {
    Reap r = {0};
    uint64_t f = ulock();
    USock *s = slot(idx);
    if (s) unref_locked(s, &r);
    uunlock(f);
    reap_finish(&r);
}

int usock_type(int idx) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    int t = s ? s->type : -1;
    uunlock(f);
    return t;
}

int usock_create(int type) {
    if (type != USOCK_STREAM && type != USOCK_SEQPACKET && type != USOCK_DGRAM) return -EINVAL;
    struct UCred c = current_cred();
    uint64_t f = ulock();
    USock *s = usock_alloc(type, c);
    if (s) s->refs = 1;
    uunlock(f);
    return s ? s->idx : -ENFILE;
}

static void link_pair(USock *a, USock *b) {
    a->peer = b; b->peer = a;
    a->state = b->state = US_CONNECTED;
    a->was_connected = b->was_connected = true;
    a->peer_cred = b->cred;
    b->peer_cred = a->cred;
}

int usock_pair(int type, int out[2]) {
    int a = usock_create(type);
    if (a < 0) return a;
    int b = usock_create(type);
    if (b < 0) { usock_unref(a); return b; }
    uint64_t f = ulock();
    link_pair(g_usock[a], g_usock[b]);
    uunlock(f);
    out[0] = a; out[1] = b;
    return 0;
}

/* ---- names ---- */

static bool name_eq(const USock *s, const char *name, uint32_t len) {
    if (!s->bound || s->name_len != len) return false;
    for (uint32_t i = 0; i < len; i++) if (s->name[i] != name[i]) return false;
    return true;
}

/* What a name means, as on Linux: a filesystem name is its socket file --
   the inode the path leads to from the caller (its chroot, its mounts: a
   socket bound into a sandbox by a bind mount is the same socket); an
   abstract name belongs to the network namespace. Looks at the
   filesystem: without g_usock_lock, in the big lock. */
#define SCOPE_ABSTRACT 0x80000000u
#define SCOPE_NONE     0xFFFFFFFFu
static uint32_t name_scope(const char *name, uint32_t len) {
    bkl_lock();
    if (len && name[0] == '\0') return SCOPE_ABSTRACT | sandbox_netns(sched_current()->proc);
    char path[USOCK_NAME_MAX + 1];
    uint32_t n = len < USOCK_NAME_MAX ? len : USOCK_NAME_MAX;
    kmemcpy(path, name, n);
    path[n] = 0;
    VfsStat st;
    if (!vfs_stat(path, &st) || !st.is_sock) return SCOPE_NONE;
    if (!vfs_may_access(path, 2)) return SCOPE_NONE;    /* connecting needs write permission on it */
    return st.first_cluster;
}

/* g_usock_lock held; scope from name_scope() */
static USock *find_bound(uint32_t scope, const char *name, uint32_t len) {
    if (scope == SCOPE_NONE) return NULL;
    bool abstract = (scope & SCOPE_ABSTRACT) != 0;
    for (int i = 0; i < USOCK_SLOTS; i++) {
        USock *s = g_usock[i];
        if (!s || !s->bound || s->scope != scope) continue;
        if (!abstract || name_eq(s, name, len)) return s;
    }
    return NULL;
}

/* Filesystem names compare up to their NUL (sun_path may carry padding);
   abstract names (leading NUL) are exactly `len` bytes. */
static uint32_t norm_name_len(const char *name, uint32_t len) {
    if (len > USOCK_NAME_MAX) len = USOCK_NAME_MAX;
    if (len == 0 || name[0] == '\0') return len;
    for (uint32_t i = 0; i < len; i++) if (name[i] == '\0') return i;
    return len;
}

int64_t usock_bind(int idx, const char *name, uint32_t len) {
    len = norm_name_len(name, len);
    if (len == 0) return -EINVAL; /* autobind isn't implemented */
    /* a filesystem name: its file was made just before (SYS_bind) */
    uint32_t scope = name_scope(name, len);
    uint64_t f = ulock();
    USock *s = slot(idx);
    int64_t ret = 0;
    if (!s) ret = -ENOTSOCK;
    else if (s->bound) ret = -EINVAL;
    else if (find_bound(scope, name, len)) ret = -EADDRINUSE;
    else if (scope == SCOPE_NONE) ret = -ENOENT;
    else {
        kmemcpy(s->name, name, len);
        s->name_len = (uint16_t)len;
        s->scope = scope;
        s->bound = true;
        s->refs++;   /* for the pin below, out of the lock */
    }
    uunlock(f);
    if (ret == 0) {
        /* its file's inode stays while it is bound (unlinked, an orphan):
           the number must not come back as another socket's name */
        if (!(scope & SCOPE_ABSTRACT)) {
            extern bool ext2_pin_inode(uint32_t inum);
            bool pinned = ext2_pin_inode(scope);
            f = ulock();
            s->pinned = pinned;
            uunlock(f);
        }
        usock_unref(idx);
    }
    return ret;
}

int64_t usock_listen(int idx, int backlog) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    int64_t ret = 0;
    if (!s) ret = -ENOTSOCK;
    else if (s->type == USOCK_DGRAM) ret = -EOPNOTSUPP;
    else if (s->state == US_CONNECTED) ret = -EINVAL;
    else if (!s->bound) ret = -EINVAL; /* no autobind */
    else {
        if (backlog <= 0 || backlog > USOCK_BACKLOG) backlog = USOCK_BACKLOG;
        s->backlog = backlog;
        s->state = US_LISTENING;
    }
    uunlock(f);
    return ret;
}

int64_t usock_connect(int idx, const char *name, uint32_t len, bool nonblock) {
    len = norm_name_len(name, len);
    if (len == 0) return -EINVAL;
    uint32_t scope = name_scope(name, len);
    /* SO_PEERCRED gives the server whoever connects, as on Linux, not
       whoever made the socket (it may have been passed on) */
    struct UCred me = current_cred();
    Reap rp = {0};
    uint64_t f = ulock();
    USock *s = slot(idx);
    if (!s) { uunlock(f); return -ENOTSOCK; }

    if (s->type == USOCK_DGRAM) {
        /* Datagram "connect" just fixes the default destination. */
        USock *t = find_bound(scope, name, len);
        int64_t ret = 0;
        if (!t || t->type != USOCK_DGRAM) ret = t ? -ECONNREFUSED : -ENOENT;
        else {
            s->peer = t;          /* one-directional: t->peer is untouched */
            s->state = US_CONNECTED;
            s->peer_cred = t->cred;
        }
        uunlock(f);
        return ret;
    }

    if (s->state == US_CONNECTED) { uunlock(f); return -EISCONN; }
    if (s->state == US_LISTENING) { uunlock(f); return -EINVAL; }

    s->cred = me;
    s->refs++; /* held across the wait below */
    int64_t ret;
    for (;;) {
        USock *l = find_bound(scope, name, len);
        if (!l) { ret = name[0] ? -ENOENT : -ECONNREFUSED; break; }
        if (l->state != US_LISTENING || l->type != s->type) { ret = -ECONNREFUSED; break; }
        if (l->npend < l->backlog) {
            USock *srv = usock_alloc(s->type, l->cred);   /* server end belongs to the listener's owner */
            if (!srv) { ret = -ENFILE; break; }
            kmemcpy(srv->name, l->name, l->name_len);
            srv->name_len = l->name_len;   /* getsockname() on the accepted fd */
            srv->scope = l->scope;
            link_pair(s, srv);
            srv->refs = 0;                 /* owned by the listener until accept() */
            l->pend[l->npend++] = srv;
            wake(l);
            ret = 0;
            break;
        }
        if (nonblock) { ret = -EAGAIN; break; }
        if (sched_dying() || usock_interrupted()) { ret = -4; break; }   /* -EINTR */
        l->refs++;
        waitqueue_wait_locked(&l->wq, SCHED_NO_DEADLINE, &g_usock_lock);
        spin_lock(&g_usock_lock);
        unref_locked(l, &rp);
    }
    unref_locked(s, &rp);
    uunlock(f);
    reap_finish(&rp);
    return ret;
}

int64_t usock_accept(int idx, bool nonblock) {
    Reap rp = {0};
    uint64_t f = ulock();
    USock *s = slot(idx);
    if (!s) { uunlock(f); return -ENOTSOCK; }
    if (s->state != US_LISTENING) { uunlock(f); return -EINVAL; }
    s->refs++;
    int64_t ret;
    for (;;) {
        if (s->npend > 0) {
            USock *c = s->pend[0];
            for (int i = 1; i < s->npend; i++) s->pend[i - 1] = s->pend[i];
            s->npend--;
            c->refs = 1;
            wake(s); /* a connect() blocked on a full backlog can proceed */
            ret = c->idx;
            break;
        }
        if (nonblock) { ret = -EAGAIN; break; }
        if (sched_dying() || usock_interrupted()) { ret = -4; break; }   /* -EINTR */
        waitqueue_wait_locked(&s->wq, SCHED_NO_DEADLINE, &g_usock_lock);
        spin_lock(&g_usock_lock);
        if (!g_usock[idx]) { ret = -EINVAL; break; } /* can't happen: we hold a ref */
    }
    unref_locked(s, &rp);
    uunlock(f);
    reap_finish(&rp);
    return ret;
}

/* ---- data ---- */

static uint64_t iov_total_r(const UIoVecR *iov, int n) {
    uint64_t t = 0;
    for (int i = 0; i < n; i++) t += iov[i].len;
    return t;
}

/* Copy `len` bytes starting at logical offset `skip` of the (user) iovec
   list. No lock held: it may fault. */
static int iov_gather(uint8_t *dst, const UIoVecR *iov, int n, uint64_t skip, uint64_t len) {
    for (int i = 0; i < n && len > 0; i++) {
        if (skip >= iov[i].len) { skip -= iov[i].len; continue; }
        uint64_t take = iov[i].len - skip;
        if (take > len) take = len;
        if (copy_from_user(dst, iov[i].base + skip, take) != 0) return -EFAULT;
        dst += take; len -= take; skip = 0;
    }
    return 0;
}

/* The kernel buffer's `len` bytes out to the (user) iovec list. No lock. */
static int iov_scatter(const UIoVecW *iov, int n, const uint8_t *src, uint64_t len) {
    for (int i = 0; i < n && len > 0; i++) {
        uint64_t take = iov[i].len < len ? iov[i].len : len;
        if (take && copy_to_user(iov[i].base, src, take) != 0) return -EFAULT;
        src += take; len -= take;
    }
    return 0;
}

static void enqueue(USock *r, UMsg *m) {
    m->next = NULL;
    if (r->rx_tail) r->rx_tail->next = m; else r->rx_head = m;
    r->rx_tail = m;
    r->rx_bytes += m->len;
    r->rx_msgs++;
}

/* one message left the queue: room for a writer again */
static void dequeued(USock *s) {
    if (s->rx_msgs) s->rx_msgs--;
    if (s->peer) wake(s->peer);
}

static UMsg *msg_new(uint32_t cap) {
    UMsg *m = (UMsg *)kmalloc(sizeof(UMsg) + cap);
    if (!m) return NULL;
    memset(m, 0, sizeof(UMsg));
    m->cap = cap;
    return m;
}

static int64_t epipe(int flags) {
    if (!(flags & UMSG_NOSIGNAL)) signal_raise_current(13 /* SIGPIPE */);
    return -EPIPE;
}

int64_t usock_send(int idx, const UIoVecR *iov, int iovcnt, VfsFile **fds, uint32_t nfds,
                   int flags, bool nonblock, const char *dest, uint32_t dest_len) {
    if (flags & UMSG_DONTWAIT) nonblock = true;
    uint64_t total = iov_total_r(iov, iovcnt);
    const struct UCred me = current_cred();
    if (nfds > USOCK_MAX_MSG_FDS) return -EINVAL;
    VfsFile **fdv = NULL;        /* the descriptors, in memory the message takes over */
    if (nfds) {
        fdv = (VfsFile **)kmalloc(nfds * sizeof *fdv);
        if (!fdv) {
            bkl_lock();
            for (uint32_t i = 0; i < nfds; i++) if (fds[i]) kfile_close(fds[i]);
            return -ENOMEM;
        }
        for (uint32_t i = 0; i < nfds; i++) fdv[i] = fds[i];
    }

    uint32_t dl = 0, dscope = SCOPE_NONE;
    if (dest) { dl = norm_name_len(dest, dest_len); dscope = name_scope(dest, dl); }

    /* What goes out is copied in first, without the lock: a seqpacket/
       datagram message whole, a stream in stages of USOCK_STAGE */
    int64_t ret = 0;
    uint64_t sent = 0;
    bool fds_sent = false;
    UMsg *stage = NULL;          /* stream: bytes [sent, sent + len - off) of the data */
    bool is_stream;
    {
        uint64_t f = ulock();
        USock *s0 = slot(idx);
        int type = s0 ? s0->type : -1;
        uunlock(f);
        if (type < 0) return -ENOTSOCK;
        is_stream = type == USOCK_STREAM;
    }
    if (!is_stream) {
        if (total > USOCK_RCVBUF) ret = -EMSGSIZE;
        else if (!(stage = msg_new((uint32_t)total))) ret = -ENOMEM;
        else if (iov_gather(stage->data, iov, iovcnt, 0, total) != 0) ret = -EFAULT;
        else stage->len = (uint32_t)total;
        if (ret) {
            if (stage) kfree(stage);
            if (fdv) kfree(fdv);
            if (nfds) { bkl_lock(); for (uint32_t i = 0; i < nfds; i++) if (fds[i]) kfile_close(fds[i]); }
            return ret;
        }
    }

    Reap rp = {0};
    uint64_t f = ulock();
    USock *s = slot(idx);
    if (!s) { ret = -ENOTSOCK; goto out_nosock; }
    s->refs++;

    for (;;) {
        if (s->wr_shut) { ret = epipe(flags); break; }

        USock *r;
        if (s->type == USOCK_DGRAM && dest) {
            r = find_bound(dscope, dest, dl);
            if (!r || r->type != USOCK_DGRAM) { ret = r ? -ECONNREFUSED : -ENOENT; break; }
        } else {
            r = s->peer;
            if (!r) {
                if (s->type == USOCK_DGRAM) ret = s->state == US_CONNECTED ? -ECONNREFUSED : -EDESTADDRREQ;
                else ret = s->was_connected ? epipe(flags) : -ENOTCONN;
                break;
            }
            if (r->rd_shut && s->type != USOCK_DGRAM) { ret = epipe(flags); break; }
        }

        uint32_t room = r->rx_bytes >= USOCK_RCVBUF ? 0 : USOCK_RCVBUF - r->rx_bytes;
        const bool msg_room = r->rx_msgs < USOCK_MAX_MSGS;

        if (s->type == USOCK_STREAM) {
            uint64_t left = total - sent;
            if (left == 0 && (fds_sent || nfds == 0)) { ret = (int64_t)sent; break; }
            uint32_t ready = stage ? stage->len - stage->off : 0;
            if (left > 0 && ready == 0) {
                /* the next stage of the user's data, out of the lock */
                uunlock(f);
                if (stage) kfree(stage);
                uint32_t n = (uint32_t)(left < USOCK_STAGE ? left : USOCK_STAGE);
                stage = msg_new(n < UMSG_MIN_CAP ? UMSG_MIN_CAP : n);
                int bad = !stage ? -ENOMEM : iov_gather(stage->data, iov, iovcnt, sent, n);
                f = ulock();
                if (bad) { ret = sent ? (int64_t)sent : bad; break; }
                stage->len = n;
                continue;   /* the socket may have changed meanwhile */
            }
            uint32_t chunk = ready < room ? ready : room;
            bool with_fds = !fds_sent && nfds > 0;
            UMsg *tail = r->rx_tail;
            bool append = !with_fds && tail && tail->nfds == 0 && tail->cap - tail->len >= chunk && chunk > 0;
            /* a new message needs a free queue slot; without one, wait */
            if ((chunk > 0 || (left == 0 && with_fds)) && (append || msg_room)) {
                if (append) {
                    kmemcpy(tail->data + tail->len, stage->data + stage->off, chunk);
                    tail->len += chunk;
                    r->rx_bytes += chunk;
                    stage->off += chunk;
                } else {
                    UMsg *m;
                    if (stage && stage->off == 0 && chunk == stage->len) {
                        m = stage;            /* the whole stage goes as it is */
                        stage = NULL;
                    } else {
                        m = msg_new(chunk < UMSG_MIN_CAP ? UMSG_MIN_CAP : chunk);
                        if (!m) { ret = sent ? (int64_t)sent : -ENOMEM; break; }
                        if (chunk) kmemcpy(m->data, stage->data + stage->off, chunk);
                        m->len = chunk;
                        if (stage) stage->off += chunk;
                    }
                    m->off = 0;
                    m->scred = me;
                    if (with_fds) {
                        m->fds = fdv;
                        fdv = NULL;
                        m->nfds = nfds;
                        fds_sent = true;
                    }
                    enqueue(r, m);
                }
                sent += chunk;
                wake(r);
                continue;
            }
            if (nonblock) { ret = sent ? (int64_t)sent : -EAGAIN; break; }
        } else {
            /* seqpacket / datagram: one atomic message */
            if (msg_room && (room >= total || r->rx_head == NULL)) {
                UMsg *m = stage;
                stage = NULL;
                m->scred = me;
                m->fds = fdv;
                fdv = NULL;
                m->nfds = nfds;
                fds_sent = true;
                if (s->bound) { kmemcpy(m->src, s->name, s->name_len); m->src_len = s->name_len; }
                enqueue(r, m);
                wake(r);
                ret = (int64_t)total;
                break;
            }
            if (nonblock) { ret = -EAGAIN; break; }
        }

        /* Wait for the receiver to drain: it wakes its peer (us) on every
           consumption. A datagram target that isn't our peer wakes its own
           queue; wait there instead. */
        if (sched_dying() || usock_interrupted()) { ret = sent ? (int64_t)sent : -4; break; }   /* -EINTR, or what went already */
        USock *wq_owner = (r->peer == s) ? s : r;
        wq_owner->refs++;
        r->refs++;
        waitqueue_wait_locked(&wq_owner->wq, SCHED_NO_DEADLINE, &g_usock_lock);
        spin_lock(&g_usock_lock);
        unref_locked(r, &rp);
        unref_locked(wq_owner, &rp);
    }
    unref_locked(s, &rp);
out_nosock:
    uunlock(f);
    if (stage) kfree(stage);
    if (fdv) kfree(fdv);
    /* fds the caller handed us are ours now: close any we didn't queue */
    if (!fds_sent) {
        for (uint32_t i = 0; i < nfds && rp.nfds < USOCK_MAX_MSG_FDS; i++) if (fds[i]) rp.fds[rp.nfds++] = fds[i];
    }
    reap_finish(&rp);
    return ret;
}

static void deliver_fds(UMsg *m, VfsFile **fds_out, uint32_t cap, uint32_t *nout, int *mflags, Reap *r) {
    for (uint32_t i = 0; i < m->nfds; i++) {
        if (*nout < cap) fds_out[(*nout)++] = m->fds[i];
        else { if (r->nfds < USOCK_MAX_MSG_FDS) r->fds[r->nfds++] = m->fds[i]; *mflags |= UMSG_CTRUNC; }
        m->fds[i] = NULL;
    }
    m->nfds = 0;
}

static void consumed(USock *s, uint32_t bytes) {
    s->rx_bytes -= bytes;
    /* room to write again for whoever feeds us */
    if (s->peer) wake(s->peer);
    wake(s);
}

int64_t usock_recv(int idx, const UIoVecW *iov, int iovcnt, int flags, bool nonblock,
                   VfsFile **fds_out, uint32_t fds_cap, uint32_t *nfds_out, int *msg_flags,
                   char *src_name, uint32_t *src_len) {
    if (flags & UMSG_DONTWAIT) nonblock = true;
    *nfds_out = 0;
    *msg_flags = 0;
    if (src_len) *src_len = 0;
    uint64_t want = 0;
    for (int i = 0; i < iovcnt; i++) want += iov[i].len;
    bool peek = (flags & UMSG_PEEK) != 0;

    /* what is taken from the queue lands here first (the lock is held
       then), and goes on to the user after */
    uint64_t cap = want < USOCK_RECV_MAX ? want : USOCK_RECV_MAX;
    uint8_t small[2048];
    uint8_t *kb = small;
    if (cap > sizeof(small)) {
        kb = (uint8_t *)kmalloc(cap);
        if (!kb) return -ENOMEM;
    }

    Reap rp = {0};
    uint64_t got = 0;
    int64_t ret;
    uint64_t f = ulock();
    USock *s = slot(idx);
    if (!s) { uunlock(f); if (kb != small) kfree(kb); return -ENOTSOCK; }
    s->refs++;
    for (;;) {
        if (s->rx_head) break;
        if (s->type != USOCK_DGRAM) {
            if (s->rd_shut || s->peer_wr_shut) { ret = 0; goto out; }
            if (!s->peer) {
                if (s->was_connected) { ret = 0; goto out; }       /* EOF */
                if (s->state != US_CONNECTED) { ret = -ENOTCONN; goto out; }
            }
        }
        if (nonblock) { ret = -EAGAIN; goto out; }
        if (sched_dying() || usock_interrupted()) { ret = -4; goto out; }   /* -EINTR */
        waitqueue_wait_locked(&s->wq, SCHED_NO_DEADLINE, &g_usock_lock);
        spin_lock(&g_usock_lock);
    }

    s->last_cred = s->rx_head->scred;
    if (s->type == USOCK_STREAM) {
        UMsg *m = s->rx_head;
        uint32_t peek_off = 0;
        while (m && got < cap) {
            if (m->nfds > 0 && got > 0) break; /* fds start a new read */
            if (m->nfds > 0 && !peek) deliver_fds(m, fds_out, fds_cap, nfds_out, msg_flags, &rp);
            uint32_t start = peek ? m->off + peek_off : m->off;
            uint32_t avail = m->len - start;
            uint64_t take = cap - got;
            if (take > avail) take = avail;
            kmemcpy(kb + got, m->data + start, take);
            got += take; start += (uint32_t)take; avail -= (uint32_t)take;
            if (peek) {
                if (avail > 0) break;
                m = m->next; peek_off = 0;
                continue;
            }
            uint32_t used = start - m->off;
            m->off = start;
            if (used) consumed(s, used);
            if (m->off >= m->len) {
                s->rx_head = m->next;
                if (!s->rx_head) s->rx_tail = NULL;
                reap_msg(&rp, m);
                dequeued(s);
                m = s->rx_head;
            } else {
                break;
            }
        }
        ret = (int64_t)got;
    } else {
        UMsg *m = s->rx_head;
        got = m->len < cap ? m->len : cap;
        kmemcpy(kb, m->data, got);
        if (m->len > want) *msg_flags |= UMSG_TRUNC;
        if (src_name && src_len && m->src_len) {
            kmemcpy(src_name, m->src, m->src_len);
            *src_len = m->src_len;
        }
        ret = (flags & UMSG_TRUNC) ? (int64_t)m->len : (int64_t)got;
        if (!peek) {
            deliver_fds(m, fds_out, fds_cap, nfds_out, msg_flags, &rp);
            s->rx_head = m->next;
            if (!s->rx_head) s->rx_tail = NULL;
            uint32_t len = m->len;
            reap_msg(&rp, m);
            dequeued(s);
            consumed(s, len);
        }
    }
out:
    unref_locked(s, &rp);
    uunlock(f);
    /* taken from the queue already: a bad buffer loses it, as on Linux */
    if (ret >= 0 && got && iov_scatter(iov, iovcnt, kb, got) != 0) ret = -EFAULT;
    if (kb != small) kfree(kb);
    reap_finish(&rp);
    return ret;
}

/* SO_PASSCRED on (or off); the state, with the sender of what the last
   recv took (Chromium's browser learns its zygote's pid this way) */
int64_t usock_set_passcred(int idx, bool on) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    if (s) s->passcred = on;
    uunlock(f);
    return s ? 0 : -ENOTSOCK;
}

bool usock_passcred(int idx, struct UCred *last) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    bool on = s && s->passcred;
    if (on && last) *last = s->last_cred;
    uunlock(f);
    return on;
}

int64_t usock_shutdown(int idx, int how) {
    if (how < 0 || how > 2) return -EINVAL;
    uint64_t f = ulock();
    USock *s = slot(idx);
    int64_t ret = 0;
    if (!s) ret = -ENOTSOCK;
    else if (s->state != US_CONNECTED && s->type != USOCK_DGRAM) ret = -ENOTCONN;
    else {
        if (how == 0 || how == 2) s->rd_shut = true;
        if (how == 1 || how == 2) {
            s->wr_shut = true;
            if (s->peer && s->peer->peer == s) { s->peer->peer_wr_shut = true; wake(s->peer); }
        }
        wake(s);
    }
    uunlock(f);
    return ret;
}

int64_t usock_getname(int idx, bool peer, char *name, uint32_t *len) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    int64_t ret = 0;
    USock *t = s;
    if (!s) ret = -ENOTSOCK;
    else if (peer && !(t = s->peer)) ret = -ENOTCONN;
    else {
        kmemcpy(name, t->name, t->name_len);
        *len = t->name_len;
    }
    uunlock(f);
    return ret;
}

int64_t usock_peercred(int idx, struct UCred *out) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    int64_t ret = 0;
    if (!s) ret = -ENOTSOCK;
    else if (!s->was_connected && s->state != US_CONNECTED) {
        out->pid = 0; out->uid = (uint32_t)-1; out->gid = (uint32_t)-1;
    } else {
        *out = s->peer_cred;
    }
    uunlock(f);
    return ret;
}

int64_t usock_sock_error(int idx) {
    (void)idx;
    return 0;
}

/* FIONREAD: a stream's or seqpacket socket's unread bytes, a datagram
   socket's next message (as Linux). Firefox's Wayland proxy asks before every read. */
int64_t usock_pending(int idx) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    int64_t n = -ENOTSOCK;
    if (s) {
        if (s->type != USOCK_DGRAM) n = s->rx_bytes;
        else n = s->rx_head ? (int64_t)(s->rx_head->len - s->rx_head->off) : 0;
    }
    uunlock(f);
    return n;
}

uint32_t usock_poll(int idx, uint32_t events, WaitQueue **wq) {
    uint64_t f = ulock();
    USock *s = slot(idx);
    uint32_t rev = 0;
    if (!s) { uunlock(f); return UPOLLERR | UPOLLHUP; }
    *wq = &s->wq;
    if (s->state == US_LISTENING) {
        if (s->npend > 0) rev |= UPOLLIN;
        uunlock(f);
        return rev & (events | UPOLLERR | UPOLLHUP);
    }
    if (s->rx_head) rev |= UPOLLIN;
    if (s->type != USOCK_DGRAM) {
        bool hup = (s->was_connected && !s->peer) || (s->rd_shut && s->wr_shut);
        if (hup) rev |= UPOLLHUP | UPOLLIN;
        if (s->peer_wr_shut || s->rd_shut) rev |= UPOLLRDHUP | UPOLLIN;
        if (s->peer && !s->wr_shut && s->peer->rx_bytes < USOCK_RCVBUF && s->peer->rx_msgs < USOCK_MAX_MSGS) rev |= UPOLLOUT;
        if (s->state == US_UNCONNECTED && !s->was_connected) rev |= UPOLLOUT | UPOLLHUP;
    } else {
        USock *r = s->peer;
        if (!r || (r->rx_bytes < USOCK_RCVBUF && r->rx_msgs < USOCK_MAX_MSGS)) rev |= UPOLLOUT;
    }
    uunlock(f);
    return rev & (events | UPOLLERR | UPOLLHUP);
}

/* The loopback TCP sockets (stream sockets named "\0inet:PORT", see
   tcp_make_local() in kernel/syscall.c) as TCP for netlink's sock_diag:
   a listener on 0.0.0.0:PORT, a connection 127.0.0.1:A -> 127.0.0.1:B. */
#include <wynland/inet_list.h>

static bool inet_port(const USock *s, uint16_t *port) {
    static const char pre[] = "\0inet:";
    if (!s || s->name_len < 7) return false;     /* (an accepted end has its listener's name, unbound) */
    for (int i = 0; i < 6; i++) if (s->name[i] != pre[i]) return false;
    uint32_t v = 0;
    for (uint32_t i = 6; i < s->name_len; i++) {
        if (s->name[i] < '0' || s->name[i] > '9') return false;
        v = v * 10 + (uint32_t)(s->name[i] - '0');
    }
    if (v > 65535) return false;
    *port = (uint16_t)v;
    return true;
}

int usock_inet_list(InetSockEnt *out, int max) {
    int n = 0;
    uint64_t f = ulock();
    for (int i = 0; i < USOCK_SLOTS && n < max; i++) {
        USock *s = g_usock[i];
        uint16_t lp, rp = 0;
        if (!s || s->type != USOCK_STREAM || !inet_port(s, &lp)) continue;
        if (s->state == US_CONNECTED && !inet_port(s->peer, &rp)) continue;
        if (s->state == US_UNCONNECTED && !s->was_connected) continue;   /* bound, not listening yet */
        InetSockEnt *e = &out[n++];
        e->lport = lp;
        e->rport = rp;
        e->lip = s->state == US_LISTENING ? 0 : 0x0100007F;
        e->rip = s->state == US_LISTENING ? 0 : 0x0100007F;
        e->state = s->state == US_LISTENING ? LTCP_LISTEN : s->state == US_CONNECTED ? LTCP_ESTABLISHED : LTCP_CLOSE_WAIT;
        e->rq = s->state == US_LISTENING ? (uint32_t)s->npend : s->rx_bytes;
        e->wq = s->state == US_LISTENING ? (uint32_t)s->backlog : 0;
        e->uid = s->cred.uid;
    }
    uunlock(f);
    return n;
}
