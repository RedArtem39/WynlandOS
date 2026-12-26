/*
 * WynlandOS - pseudo-terminals and their line discipline
 * (include/wynland/tty.h)
 *
 * Locking: one spinlock over the table and every terminal in it (a call
 * holds it for 256 characters at most). Users' memory is copied outside
 * it, and signals are sent after it (tasks_lock() is never taken with it
 * held). A terminal lives as long as an fd of either side; the fd is held
 * for the whole call (kernel/syscall.c fd_hold()), so what a sleeping
 * reader waits on stays. A sleep starts from waitqueue_seq() read before
 * the look: a wake-up in between is not lost.
 */

#include <wynland/sandbox.h>
#include <wynland/tty.h>
#include <wynland/types.h>
#include <wynland/heap.h>
#include <wynland/sched.h>
#include <wynland/process.h>
#include <wynland/signal.h>
#include <wynland/waitqueue.h>
#include <wynland/spinlock.h>
#include <wynland/usercopy.h>

extern uint64_t timer_get_ms(void);
extern WaitQueue g_poll_any_wq;

#define PTY_BUF   4096
#define PTY_LINE  4096

/* struct termios as the Linux kernel has it (TCGETS/TCSETS): glibc
   converts from its own, larger one */
#define KNCCS 19
typedef struct {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[KNCCS];
} KTermios;
_Static_assert(sizeof(KTermios) == 36, "kernel termios layout");

typedef struct { uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel; } KWinsize;

/* c_cc indices */
enum { VINTR_ = 0, VQUIT_ = 1, VERASE_ = 2, VKILL_ = 3, VEOF_ = 4, VTIME_ = 5, VMIN_ = 6,
       VSTART_ = 8, VSTOP_ = 9, VSUSP_ = 10, VEOL_ = 11, VREPRINT_ = 12, VDISCARD_ = 13,
       VWERASE_ = 14, VLNEXT_ = 15, VEOL2_ = 16 };
/* flags (octal, as in <asm-generic/termbits.h>) */
#define I_INLCR  0000100
#define I_IGNCR  0000200
#define I_ICRNL  0000400
#define I_IXON   0002000
#define I_IUTF8  0040000
#define O_OPOST  0000001
#define O_ONLCR  0000004
#define C_B38400 0000017
#define C_CS8    0000060
#define C_CREAD  0000200
#define C_HUPCL  0002000
#define L_ISIG   0000001
#define L_ICANON 0000002
#define L_ECHO   0000010
#define L_ECHOE  0000020
#define L_ECHOK  0000040
#define L_ECHONL 0000100
#define L_NOFLSH 0000200
#define L_ECHOCTL 0001000
#define L_ECHOKE 0004000
#define L_IEXTEN 0100000

typedef struct Pty {
    uint8_t  in[PTY_BUF];          /* input the slave reads (cooked) */
    uint32_t in_head, in_count;
    uint8_t  out[PTY_BUF];         /* output the master reads */
    uint32_t out_head, out_count;
    uint8_t  line[PTY_LINE];       /* the canonical line being edited */
    uint32_t line_len;
    uint32_t eofs;                 /* ^D on an empty line: reads that return 0 */
    KTermios term;
    KWinsize ws;
    int      master_refs, slave_refs;
    bool     hung;                 /* the master is gone */
    bool     slave_opened;         /* a slave was ever open: the master may see -EIO */
    bool     dead;                 /* its last fd is gone: being taken away */
    uint32_t sigs;                 /* typed signals to send once the lock is let go: a bit each */
    uint64_t session;              /* controlling terminal of this session (0: none) */
    uint64_t fg_pgrp;              /* the foreground process group */
    WaitQueue in_wq;               /* slave readers, master writers */
    WaitQueue out_wq;              /* master readers, slave writers */
} Pty;

static Pty *g_pty[MAX_PTYS];

static Spinlock g_pty_lock = SPINLOCK_INIT("pty");
static uint64_t lock(void) { return spin_lock_irqsave(&g_pty_lock); }
static void unlock(uint64_t f) { spin_unlock_irqrestore(&g_pty_lock, f); }

/* (g_pty_lock held) */
static Pty *get(int idx) { Pty *p = (idx >= 0 && idx < MAX_PTYS) ? g_pty[idx] : NULL; return p && !p->dead ? p : NULL; }
bool pty_exists(int idx) {
    uint64_t f = lock();
    bool is = get(idx) != NULL;
    unlock(f);
    return is;
}

static void wake(Pty *p) {
    waitqueue_wake_all(&p->in_wq);
    waitqueue_wake_all(&p->out_wq);
    waitqueue_wake_all(&g_poll_any_wq);
}

/* a deliverable signal is waiting: a blocked read/write ends with -EINTR */
static bool interrupted(void) {
    return sched_dying() || signal_actionable(sched_current());
}

int pty_alloc(void) {
    Pty *p = (Pty *)kmalloc(sizeof(Pty));
    if (!p) return -12;
    memset(p, 0, sizeof(*p));
    p->term.c_iflag = I_ICRNL | I_IXON | I_IUTF8;
    p->term.c_oflag = O_OPOST | O_ONLCR;
    p->term.c_cflag = C_B38400 | C_CS8 | C_CREAD | C_HUPCL;
    p->term.c_lflag = L_ISIG | L_ICANON | L_ECHO | L_ECHOE | L_ECHOK | L_ECHOCTL | L_ECHOKE | L_IEXTEN;
    static const uint8_t cc[KNCCS] = { 3, 0x1c, 0x7f, 0x15, 4, 0, 1, 0, 0x11, 0x13, 0x1a, 0, 0x12, 0x0f, 0x17, 0x16, 0 };
    memcpy(p->term.c_cc, cc, KNCCS);
    p->ws.ws_row = 24;
    p->ws.ws_col = 80;
    p->master_refs = 1;                  /* the caller's: another's open and close of the slave must not end it */
    uint64_t f = lock();
    for (int i = 0; i < MAX_PTYS; i++) {
        if (g_pty[i]) continue;
        g_pty[i] = p;
        unlock(f);
        return i;
    }
    unlock(f);
    kfree(p);
    return -23; /* -ENFILE */
}

bool pty_ref(int idx, bool master) {
    uint64_t f = lock();
    Pty *p = get(idx);
    if (p) { if (master) p->master_refs++; else { p->slave_refs++; p->slave_opened = true; } }
    unlock(f);
    return p != NULL;
}

/* SIGnal every process of a group; a sleeping one is woken when the
   signal will do something */
static void signal_pgrp(uint64_t pgrp, int sig) {
    if (!pgrp) return;
    uint64_t f = tasks_lock();
    for (Process *q = process_list_head(); q; q = q->next)
        if (q->pgid == pgrp && !q->exited && q->pid != 0) signal_send_locked(q, sig, NULL);
    tasks_unlock(f);
}

/* the lock let go, then what was typed for the foreground: ^C, ^\\, ^Z */
static void unlock_signal(Pty *p, uint64_t f) {
    const uint32_t sigs = p->sigs;
    const uint64_t to = p->fg_pgrp;
    p->sigs = 0;
    unlock(f);
    for (int s = 1; sigs >> s; s++) if (sigs >> s & 1) signal_pgrp(to, s);
}

void pty_unref(int idx, bool master) {
    uint64_t f = lock();
    Pty *p = get(idx);
    if (!p) { unlock(f); return; }
    if (master) {
        if (p->master_refs > 0 && --p->master_refs == 0) {
            /* hangup: the session's foreground hears of it */
            p->hung = true;
            p->sigs |= 1u << 1 /* SIGHUP */ | 1u << 18 /* SIGCONT */;
        }
    } else if (p->slave_refs > 0) {
        p->slave_refs--;
    }
    const bool last = p->master_refs == 0 && p->slave_refs == 0;
    if (last) p->dead = true;            /* (nobody finds it now; its number is not free yet) */
    wake(p);
    unlock_signal(p, f);                 /* (it reads the terminal before the lock goes, nothing after) */
    if (!last) return;
    /* no process keeps it as its terminal */
    uint64_t tf = tasks_lock();
    for (Process *q = process_list_head(); q; q = q->next)
        if (q->ctty == idx + 1) q->ctty = 0;
    tasks_unlock(tf);
    f = lock();
    g_pty[idx] = NULL;
    unlock(f);
    kfree(p);
}

/* ---------------------------------------------------------------- rings */

static bool ring_put(uint8_t *buf, uint32_t head, uint32_t *count, uint8_t c) {
    if (*count >= PTY_BUF) return false;
    buf[(head + *count) % PTY_BUF] = c;
    (*count)++;
    return true;
}

static uint8_t ring_get(uint8_t *buf, uint32_t *head, uint32_t *count) {
    uint8_t c = buf[*head];
    *head = (*head + 1) % PTY_BUF;
    (*count)--;
    return c;
}

/* output towards the master, with OPOST/ONLCR; false when it is full */
static bool out_char(Pty *p, uint8_t c) {
    if ((p->term.c_oflag & O_OPOST) && (p->term.c_oflag & O_ONLCR) && c == '\n') {
        if (p->out_count + 2 > PTY_BUF) return false;
        ring_put(p->out, p->out_head, &p->out_count, '\r');
    }
    return ring_put(p->out, p->out_head, &p->out_count, c);
}

/* echo of one input character: control characters as ^X with ECHOCTL */
static void echo_char(Pty *p, uint8_t c) {
    if (!(p->term.c_lflag & L_ECHO)) {
        if (c == '\n' && (p->term.c_lflag & L_ECHONL) && (p->term.c_lflag & L_ICANON)) out_char(p, c);
        return;
    }
    if ((p->term.c_lflag & L_ECHOCTL) && c < 32 && c != '\n' && c != '\t') {
        out_char(p, '^');
        out_char(p, (uint8_t)(c + '@'));
    } else if ((p->term.c_lflag & L_ECHOCTL) && c == 0x7f) {
        out_char(p, '^');
        out_char(p, '?');
    } else {
        out_char(p, c);
    }
}

/* erase the last character of the line (UTF-8 aware: a whole code point) */
static void erase_one(Pty *p) {
    if (!p->line_len) return;
    uint32_t n = 1;
    if (p->term.c_iflag & I_IUTF8)
        while (n < p->line_len && (p->line[p->line_len - n] & 0xC0) == 0x80) n++;
    uint8_t first = p->line[p->line_len - n];
    p->line_len -= n;
    if ((p->term.c_lflag & L_ECHO) && (p->term.c_lflag & L_ECHOE)) {
        int cols = ((p->term.c_lflag & L_ECHOCTL) && (first < 32 || first == 0x7f)) ? 2 : 1;
        for (int k = 0; k < cols; k++) { out_char(p, '\b'); out_char(p, ' '); out_char(p, '\b'); }
    }
}

/* the edited line goes where the slave reads it */
static void commit_line(Pty *p) {
    for (uint32_t i = 0; i < p->line_len; i++) ring_put(p->in, p->in_head, &p->in_count, p->line[i]);
    p->line_len = 0;
}

/* one character typed (written to the master): false when there is no
   room for it now (raw mode, input full) */
static bool input_char(Pty *p, uint8_t c) {
    KTermios *t = &p->term;
    if (c == '\r') {
        if (t->c_iflag & I_IGNCR) return true;
        if (t->c_iflag & I_ICRNL) c = '\n';
    } else if (c == '\n' && (t->c_iflag & I_INLCR)) {
        c = '\r';
    }
    if (t->c_lflag & L_ISIG) {
        int sig = 0;
        if (c == t->c_cc[VINTR_] && c) sig = 2;
        else if (c == t->c_cc[VQUIT_] && c) sig = 3;
        else if (c == t->c_cc[VSUSP_] && c) sig = 20;
        if (sig) {
            if (!(t->c_lflag & L_NOFLSH)) { p->line_len = 0; p->in_count = 0; p->eofs = 0; }
            echo_char(p, c);
            p->sigs |= 1u << sig;                         /* (unlock_signal()) */
            return true;
        }
    }
    if (t->c_lflag & L_ICANON) {
        if (c == t->c_cc[VERASE_] || c == 0x7f || c == '\b') { erase_one(p); return true; }
        if (c == t->c_cc[VKILL_] && c) {
            while (p->line_len) erase_one(p);
            return true;
        }
        if (c == t->c_cc[VWERASE_] && c && (t->c_lflag & L_IEXTEN)) {
            while (p->line_len && p->line[p->line_len - 1] == ' ') erase_one(p);
            while (p->line_len && p->line[p->line_len - 1] != ' ') erase_one(p);
            return true;
        }
        if (c == t->c_cc[VEOF_] && c) {
            if (p->line_len) commit_line(p); else p->eofs++;
            return true;
        }
        bool eol = c == '\n' || (c && (c == t->c_cc[VEOL_] || c == t->c_cc[VEOL2_]));
        /* full: anything but the newline that ends the line is lost (the
           last slot of the line is kept for it) */
        if (p->line_len >= PTY_LINE - 1 && !eol) return true;
        if (p->in_count + p->line_len + 1 > PTY_BUF) return eol ? false : true;
        p->line[p->line_len++] = c;
        echo_char(p, c);
        if (eol) commit_line(p);
        return true;
    }
    if (p->in_count >= PTY_BUF) return false;
    ring_put(p->in, p->in_head, &p->in_count, c);
    echo_char(p, c);
    return true;
}

/* ---------------------------------------------------------------- I/O */

int64_t pty_read(int idx, bool master, void *ubuf, uint32_t n, bool nonblock) {
    if (n == 0) return 0;
    uint8_t kb[256];
    uint32_t done = 0;
    uint64_t deadline = 0;
    bool line_end = false;
    while (done < n && !line_end) {
        const uint64_t seq = waitqueue_seq();
        uint64_t f = lock();
        Pty *p = get(idx);
        if (!p) { unlock(f); return done ? (int64_t)done : -9; }
        const bool canon = !master && (p->term.c_lflag & L_ICANON) != 0;
        if (master ? p->out_count == 0 : p->in_count == 0) {
            /* nothing (more): what there was, or why there is nothing, or a wait */
            const uint8_t vmin = p->term.c_cc[VMIN_], vtime = p->term.c_cc[VTIME_];
            const bool timed = !master && !canon && vmin == 0;
            if (timed && vtime && !deadline) deadline = timer_get_ms() + (uint64_t)vtime * 100;
            int64_t r = 1;                                              /* wait */
            if (done) r = (int64_t)done;
            else if (master && p->slave_refs == 0 && p->slave_opened) r = -5;   /* -EIO: the other side is gone */
            else if (!master && p->hung) r = 0;
            else if (canon && p->eofs) { p->eofs--; r = 0; }
            else if (timed && (!vtime || timer_get_ms() >= deadline)) r = 0;
            else if (nonblock) r = -11;
            WaitQueue *wq = master ? &p->out_wq : &p->in_wq;
            unlock(f);
            if (done || r != 1) return r;
            if (interrupted()) return -4;
            waitqueue_wait_ms_seq(wq, timed ? deadline : timer_get_ms() + 1000, seq);
            continue;
        }
        uint32_t k = 0;
        while (k < sizeof(kb) && done + k < n && (master ? p->out_count : p->in_count)) {
            if (master) { kb[k++] = ring_get(p->out, &p->out_head, &p->out_count); continue; }
            uint8_t c = ring_get(p->in, &p->in_head, &p->in_count);
            kb[k++] = c;
            if (canon && (c == '\n' || (c && (c == p->term.c_cc[VEOL_] || c == p->term.c_cc[VEOL2_])))) {
                line_end = true;   /* a canonical read ends with its line */
                break;
            }
        }
        wake(p);                                                        /* room for the other side */
        unlock(f);
        if (copy_to_user((uint8_t *)ubuf + done, kb, k) != 0) return done ? (int64_t)done : -14;
        done += k;
    }
    return (int64_t)done;
}

int64_t pty_write(int idx, bool master, const void *ubuf, uint32_t n, bool nonblock) {
    uint8_t kb[256];
    uint32_t done = 0;
    while (done < n) {
        uint32_t k = n - done < sizeof(kb) ? n - done : (uint32_t)sizeof(kb);
        if (copy_from_user(kb, (const uint8_t *)ubuf + done, k) != 0) return done ? (int64_t)done : -14;
        const uint64_t seq = waitqueue_seq();
        uint64_t f = lock();
        Pty *p = get(idx);
        if (!p) { unlock(f); return done ? (int64_t)done : -9; }
        uint32_t i = 0;
        for (; i < k; i++) {
            if (master ? !input_char(p, kb[i]) : !out_char(p, kb[i])) break;
        }
        done += i;
        if (i) wake(p);
        const bool hung = !master && p->hung;
        WaitQueue *wq = master ? &p->in_wq : &p->out_wq;
        unlock_signal(p, f);
        if (hung) return done ? (int64_t)done : -5;
        if (i < k) {
            /* full: what went in is reported; with nothing at all, wait */
            if (done) return (int64_t)done;
            if (nonblock) return -11;
            if (interrupted()) return -4;
            waitqueue_wait_ms_seq(wq, timer_get_ms() + 1000, seq);
        }
    }
    return (int64_t)done;
}

uint32_t pty_poll(int idx, bool master, uint32_t events, WaitQueue **wq) {
    uint64_t f = lock();
    Pty *p = get(idx);
    if (!p) { unlock(f); return 0x0008 /* POLLERR */; }
    uint32_t r = 0;
    if (master) {
        if (p->out_count) r |= 0x0001;                   /* POLLIN */
        if (p->slave_refs == 0 && p->slave_opened) r |= 0x0010;   /* POLLHUP */
        if (p->in_count + p->line_len < PTY_BUF) r |= 0x0004;  /* POLLOUT */
        if (wq) *wq = &p->out_wq;
    } else {
        bool canon = (p->term.c_lflag & L_ICANON) != 0;
        if (p->in_count || (canon && p->eofs) || p->hung) r |= 0x0001;
        if (p->hung) r |= 0x0010;
        if (p->out_count + 2 <= PTY_BUF) r |= 0x0004;
        if (wq) *wq = &p->in_wq;
    }
    unlock(f);
    return r & (events | 0x0018);
}

/* ---------------------------------------------------------------- control */

/* (g_pty_lock held) */
static int ctty_of(const Process *p) {
    const int t = p ? __atomic_load_n(&p->ctty, __ATOMIC_ACQUIRE) : 0;
    return t && get(t - 1) ? t - 1 : -1;
}

int pty_ctty(Process *p) {
    uint64_t f = lock();
    int r = ctty_of(p);
    unlock(f);
    return r;
}

static void make_ctty(Pty *pt, int idx, Process *p) {
    pt->session = p->sid;
    pt->fg_pgrp = p->pgid;
    p->ctty = idx + 1;
}

void pty_open_slave(int idx, Process *p, bool noctty) {
    if (!p || noctty) return;
    uint64_t f = lock();
    Pty *pt = get(idx);
    if (pt && p->pid == p->sid && !p->ctty && !pt->session) make_ctty(pt, idx, p);
    unlock(f);
}

void pty_detach(Process *p) {
    if (p) p->ctty = 0;
}

static int64_t ioctl_locked(Pty *p, int idx, bool master, uint64_t req, uint64_t arg, void *b, uint32_t *back);

/* what each request takes from the caller (the copy is made before the
   lock); what it gives back is copied after it */
static uint32_t ioctl_takes(uint64_t req) {
    switch (req) {
    case 0x5402: case 0x5403: case 0x5404: case 0x402C542B: case 0x402C542C: case 0x402C542D: return sizeof(KTermios);
    case 0x5414: return sizeof(KWinsize);
    case 0x5410: return 4;
    }
    return 0;
}

int64_t pty_ioctl(int idx, bool master, uint64_t req, uint64_t argp) {
    uint8_t b[64];
    uint32_t back = 0;
    const uint32_t in = ioctl_takes(req);
    memset(b, 0, sizeof b);
    if (in && copy_from_user(b, (const void *)argp, in) != 0) return -14;
    uint64_t gg = 0;
    if (req == 0x5410) { /* TIOCSPGRP */
        int32_t g;
        memcpy(&g, b, 4);
        if (g <= 0) return -22;
        /* a group of the caller's pid namespace, in this terminal's session
           (it let a sandboxed process aim ^C at any group of the system) */
        gg = pid_from_ns((uint64_t)g, sched_current()->proc);
        uint64_t f = lock();
        Pty *p = get(idx);
        const uint64_t session = p ? p->session : 0;
        const bool mine = p && (master || ctty_of(sched_current()->proc) == idx);
        unlock(f);
        if (!mine) return -25;
        bool found = false;
        f = tasks_lock();
        for (Process *q = process_list_head(); gg && q && !found; q = q->next)
            if (!q->exited && q->pgid == gg && (!session || q->sid == session)) found = true;
        tasks_unlock(f);
        if (!found) return -1;                                /* -EPERM */
    }
    uint64_t f = lock();
    Pty *p = get(idx);
    if (!p) { unlock(f); return -9; }
    int64_t r = ioctl_locked(p, idx, master, req, req == 0x5410 ? gg : argp, b, &back);
    unlock_signal(p, f);
    if (r == 0 && back && copy_to_user((void *)argp, b, back) != 0) return -14;
    return r;
}

static int64_t ioctl_locked(Pty *p, int idx, bool master, uint64_t req, uint64_t arg, void *b, uint32_t *back) {
    Process *me = sched_current()->proc;
    uint32_t v = 0;
    switch (req) {
    case 0x5401: /* TCGETS */
        memcpy(b, &p->term, *back = sizeof(p->term));
        return 0;
    case 0x5402: case 0x5403: case 0x5404: /* TCSETS, TCSETSW, TCSETSF */
    case 0x402C542B: case 0x402C542C: case 0x402C542D: { /* TCSETS2, TCSETSW2, TCSETSF2: the speeds after it are nothing here */
        KTermios nt;
        memcpy(&nt, b, sizeof nt);
        if (req == 0x5404 || req == 0x402C542D) { p->in_count = 0; p->line_len = 0; p->eofs = 0; }
        /* leaving canonical mode: a half-typed line becomes readable */
        if ((p->term.c_lflag & L_ICANON) && !(nt.c_lflag & L_ICANON)) commit_line(p);
        p->term = nt;
        wake(p);
        return 0;
    }
    case 0x802C542A: { /* TCGETS2: termios + input/output speeds (glibc 2.42's tcgetattr) */
        struct { KTermios t; uint32_t ispeed, ospeed; } __attribute__((packed)) t2 = { p->term, 38400, 38400 };
        _Static_assert(sizeof(t2) == 44, "termios2 layout");
        memcpy(b, &t2, *back = sizeof(t2));
        return 0;
    }
    case 0x5413: /* TIOCGWINSZ */
        memcpy(b, &p->ws, *back = sizeof(p->ws));
        return 0;
    case 0x5414: { /* TIOCSWINSZ */
        KWinsize w;
        memcpy(&w, b, sizeof w);
        if (w.ws_row != p->ws.ws_row || w.ws_col != p->ws.ws_col) p->sigs |= 1u << 28 /* SIGWINCH */;
        p->ws = w;
        return 0;
    }
    case 0x540F: /* TIOCGPGRP */
        if (!master && ctty_of(me) != idx) return -25;
        v = (uint32_t)pid_to_ns(p->fg_pgrp, me);
        break;
    case 0x5410: /* TIOCSPGRP: checked by the caller */
        p->fg_pgrp = arg;
        return 0;
    case 0x5429: /* TIOCGSID */
        v = (uint32_t)pid_to_ns(p->session, me);
        if (!v) return -25;
        break;
    case 0x540E: /* TIOCSCTTY */
        if (master) return -25;
        if (me->pid != me->sid) return -1;               /* -EPERM: not a session leader */
        if (ctty_of(me) == idx) return 0;
        if (p->session && p->session != me->sid && !(arg == 1 && me->uid == 0)) return -1;
        make_ctty(p, idx, me);
        return 0;
    case 0x5422: /* TIOCNOTTY */
        if (ctty_of(me) != idx) return -25;
        if (me->pid == me->sid) { p->session = 0; p->fg_pgrp = 0; }
        me->ctty = 0;
        return 0;
    case 0x541B: /* FIONREAD */
        v = master ? p->out_count : p->in_count;
        break;
    case 0x5411: /* TIOCOUTQ */
        v = master ? p->in_count : p->out_count;
        break;
    case 0x540B: /* TCFLSH: 0 input, 1 output, 2 both */
        if (arg == 0 || arg == 2) { p->in_count = 0; p->line_len = 0; p->eofs = 0; }
        if (arg == 1 || arg == 2) p->out_count = 0;
        wake(p);
        return 0;
    case 0x80045430: /* TIOCGPTN */
        if (!master) return -25;
        v = (uint32_t)idx;
        break;
    case 0x80045439: /* TIOCGPTLCK */
    case 0x5424: /* TIOCGETD: N_TTY */
        break;
    case 0x40045431: /* TIOCSPTLCK */
    case 0x5409: case 0x5425: case 0x5427: case 0x5428:  /* TCSBRK, TCSBRKP, TIOCSBRK, TIOCCBRK */
    case 0x540A: /* TCXONC */
    case 0x540C: case 0x540D: /* TIOCEXCL, TIOCNXCL */
    case 0x5423: /* TIOCSETD */
        return 0;
    default:
        return -25; /* -ENOTTY */
    }
    memcpy(b, &v, *back = 4);
    return 0;
}
