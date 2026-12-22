/* WynlandOS - the syscalls' 32-bit arguments (x86-64).
 *
 * An argument declared int or unsigned int (an fd, flags, a mode, a
 * timeout, a pid, a signal) arrives in a 64-bit register whose upper half
 * is not the caller's: what a previous computation left there. Linux casts
 * each such argument to its declared type first (SYSCALL_DEFINE's
 * __SC_CAST); this kernel took the whole register -- with garbage above,
 * an fd was "bad", flags "unknown", a poll timeout invalid, a shutdown not
 * done (tests/sys32: 16 of 41 calls differed; programs that loop on an
 * error spun).
 *
 * SYSARGS32[nr]: two bits per argument, a1 in the lowest: 1 = int
 * (sign-extended from the low half), 2 = unsigned int (zero-extended).
 * Arguments 1 to 5 only: the sixth is the caller's r9 in the saved frame.
 * (umode_t, uid_t, gid_t, key_t, pid_t, clockid_t, timer_t, rwf_t: 32 bits
 * or less on x86-64, taken as unsigned / int as Linux declares them.)
 */
#pragma once
#include <wynland/types.h>

#define SA_I 1u
#define SA_U 2u
#define SA(a1, a2, a3, a4, a5) ((uint16_t)((a1) | ((a2) << 2) | ((a3) << 4) | ((a4) << 6) | ((a5) << 8)))
#define _ 0u

static const uint16_t SYSARGS32[460] = {
    [0]   = SA(SA_U, _, _, _, _),            /* read(unsigned int fd, ...) */
    [1]   = SA(SA_U, _, _, _, _),            /* write */
    [2]   = SA(_, SA_I, SA_U, _, _),         /* open(path, int flags, umode_t) */
    [3]   = SA(SA_U, _, _, _, _),            /* close */
    [5]   = SA(SA_U, _, _, _, _),            /* fstat */
    [7]   = SA(_, SA_U, SA_I, _, _),         /* poll(fds, unsigned nfds, int timeout) */
    [8]   = SA(SA_U, _, SA_U, _, _),         /* lseek(fd, off, unsigned whence) */
    [9]   = SA(_, _, _, _, SA_I),            /* mmap(..., fd, off): an unsigned long, but fget() takes 32 bits */
    [13]  = SA(SA_I, _, _, _, _),            /* rt_sigaction(int sig, ...) */
    [14]  = SA(SA_I, _, _, _, _),            /* rt_sigprocmask(int how, ...) */
    [16]  = SA(SA_U, SA_U, _, _, _),         /* ioctl(fd, unsigned cmd, arg) */
    [17]  = SA(SA_U, _, _, _, _),            /* pread64 */
    [18]  = SA(SA_U, _, _, _, _),            /* pwrite64 */
    [19]  = SA(SA_U, _, _, _, _),            /* readv (fdget takes an unsigned int) */
    [20]  = SA(SA_U, _, _, _, _),            /* writev */
    [21]  = SA(_, SA_I, _, _, _),            /* access(path, int mode) */
    [23]  = SA(SA_I, _, _, _, _),            /* select(int n, ...) */
    [26]  = SA(_, _, SA_I, _, _),            /* msync(.., int flags) */
    [28]  = SA(_, _, SA_I, _, _),            /* madvise(.., int behavior) */
    [29]  = SA(SA_I, _, SA_I, _, _),         /* shmget(key, size, int flag) */
    [30]  = SA(SA_I, _, SA_I, _, _),         /* shmat(int id, addr, int flag) */
    [31]  = SA(SA_I, SA_I, _, _, _),         /* shmctl */
    [32]  = SA(SA_U, _, _, _, _),            /* dup */
    [33]  = SA(SA_U, SA_U, _, _, _),         /* dup2 */
    [36]  = SA(SA_I, _, _, _, _),            /* getitimer(int which) */
    [37]  = SA(SA_U, _, _, _, _),            /* alarm(unsigned) */
    [38]  = SA(SA_I, _, _, _, _),            /* setitimer */
    [40]  = SA(SA_I, SA_I, _, _, _),         /* sendfile(int out, int in, ...) */
    [41]  = SA(SA_I, SA_I, SA_I, _, _),      /* socket */
    [42]  = SA(SA_I, _, SA_I, _, _),         /* connect(fd, addr, int len) */
    [43]  = SA(SA_I, _, _, _, _),            /* accept */
    [44]  = SA(SA_I, _, _, SA_U, _),         /* sendto(fd, buf, len, unsigned flags, addr, int addrlen) */
    [45]  = SA(SA_I, _, _, SA_U, _),         /* recvfrom */
    [46]  = SA(SA_I, _, SA_U, _, _),         /* sendmsg(fd, msg, unsigned flags) */
    [47]  = SA(SA_I, _, SA_U, _, _),         /* recvmsg */
    [48]  = SA(SA_I, SA_I, _, _, _),         /* shutdown(int fd, int how) */
    [49]  = SA(SA_I, _, SA_I, _, _),         /* bind */
    [50]  = SA(SA_I, SA_I, _, _, _),         /* listen */
    [51]  = SA(SA_I, _, _, _, _),            /* getsockname */
    [52]  = SA(SA_I, _, _, _, _),            /* getpeername */
    [53]  = SA(SA_I, SA_I, SA_I, _, _),      /* socketpair */
    [54]  = SA(SA_I, SA_I, SA_I, _, SA_I),   /* setsockopt(fd, level, name, val, int len) */
    [55]  = SA(SA_I, SA_I, SA_I, _, _),      /* getsockopt */
    [60]  = SA(SA_I, _, _, _, _),            /* exit(int) */
    [61]  = SA(SA_I, _, SA_I, _, _),         /* wait4(pid, status, int options, ru) */
    [62]  = SA(SA_I, SA_I, _, _, _),         /* kill(pid, int sig) */
    [64]  = SA(SA_I, SA_I, SA_I, _, _),      /* semget */
    [65]  = SA(SA_I, _, SA_U, _, _),         /* semop */
    [66]  = SA(SA_I, SA_I, SA_I, _, _),      /* semctl */
    [68]  = SA(SA_I, SA_I, _, _, _),         /* msgget */
    [69]  = SA(SA_I, _, _, SA_I, _),         /* msgsnd */
    [70]  = SA(SA_I, _, _, _, SA_I),         /* msgrcv */
    [71]  = SA(SA_I, SA_I, _, _, _),         /* msgctl */
    [72]  = SA(SA_U, SA_U, _, _, _),         /* fcntl(fd, unsigned cmd, arg) */
    [73]  = SA(SA_U, SA_U, _, _, _),         /* flock */
    [74]  = SA(SA_U, _, _, _, _),            /* fsync */
    [75]  = SA(SA_U, _, _, _, _),            /* fdatasync */
    [77]  = SA(SA_U, _, _, _, _),            /* ftruncate */
    [78]  = SA(SA_U, _, SA_U, _, _),         /* getdents */
    [81]  = SA(SA_U, _, _, _, _),            /* fchdir */
    [83]  = SA(_, SA_U, _, _, _),            /* mkdir(path, umode_t) */
    [85]  = SA(_, SA_U, _, _, _),            /* creat */
    [89]  = SA(_, _, SA_I, _, _),            /* readlink(path, buf, int size) */
    [90]  = SA(_, SA_U, _, _, _),            /* chmod */
    [91]  = SA(SA_U, SA_U, _, _, _),         /* fchmod */
    [92]  = SA(_, SA_U, SA_U, _, _),         /* chown */
    [93]  = SA(SA_U, SA_U, SA_U, _, _),      /* fchown */
    [94]  = SA(_, SA_U, SA_U, _, _),         /* lchown */
    [95]  = SA(SA_I, _, _, _, _),            /* umask(int) */
    [97]  = SA(SA_U, _, _, _, _),            /* getrlimit(unsigned resource) */
    [98]  = SA(SA_I, _, _, _, _),            /* getrusage(int who) */
    [103] = SA(SA_I, _, SA_I, _, _),         /* syslog */
    [105] = SA(SA_U, _, _, _, _),            /* setuid */
    [106] = SA(SA_U, _, _, _, _),            /* setgid */
    [109] = SA(SA_I, SA_I, _, _, _),         /* setpgid */
    [113] = SA(SA_U, SA_U, _, _, _),         /* setreuid */
    [114] = SA(SA_U, SA_U, _, _, _),         /* setregid */
    [115] = SA(SA_I, _, _, _, _),            /* getgroups(int) */
    [116] = SA(SA_I, _, _, _, _),            /* setgroups(int) */
    [117] = SA(SA_U, SA_U, SA_U, _, _),      /* setresuid */
    [119] = SA(SA_U, SA_U, SA_U, _, _),      /* setresgid */
    [121] = SA(SA_I, _, _, _, _),            /* getpgid */
    [122] = SA(SA_U, _, _, _, _),            /* setfsuid */
    [123] = SA(SA_U, _, _, _, _),            /* setfsgid */
    [124] = SA(SA_I, _, _, _, _),            /* getsid */
    [129] = SA(SA_I, SA_I, _, _, _),         /* rt_sigqueueinfo */
    [133] = SA(_, SA_U, SA_U, _, _),         /* mknod */
    [135] = SA(SA_U, _, _, _, _),            /* personality */
    [138] = SA(SA_U, _, _, _, _),            /* fstatfs */
    [140] = SA(SA_I, SA_I, _, _, _),         /* getpriority */
    [141] = SA(SA_I, SA_I, SA_I, _, _),      /* setpriority */
    [142] = SA(SA_I, _, _, _, _),            /* sched_setparam */
    [143] = SA(SA_I, _, _, _, _),            /* sched_getparam */
    [144] = SA(SA_I, SA_I, _, _, _),         /* sched_setscheduler */
    [145] = SA(SA_I, _, _, _, _),            /* sched_getscheduler */
    [146] = SA(SA_I, _, _, _, _),            /* sched_get_priority_max */
    [147] = SA(SA_I, _, _, _, _),            /* sched_get_priority_min */
    [148] = SA(SA_I, _, _, _, _),            /* sched_rr_get_interval */
    [151] = SA(SA_I, _, _, _, _),            /* mlockall */
    [157] = SA(SA_I, _, _, _, _),            /* prctl(int option, ...) */
    [158] = SA(SA_I, _, _, _, _),            /* arch_prctl(int code, ...) */
    [160] = SA(SA_U, _, _, _, _),            /* setrlimit */
    [166] = SA(_, SA_I, _, _, _),            /* umount2 */
    [187] = SA(SA_I, _, _, _, _),            /* readahead */
    [188] = SA(_, _, _, _, SA_I),            /* setxattr(.., int flags) */
    [189] = SA(_, _, _, _, SA_I),            /* lsetxattr */
    [190] = SA(SA_I, _, _, _, SA_I),         /* fsetxattr */
    [193] = SA(SA_I, _, _, _, _),            /* fgetxattr */
    [196] = SA(SA_I, _, _, _, _),            /* flistxattr */
    [199] = SA(SA_I, _, _, _, _),            /* fremovexattr */
    [200] = SA(SA_I, SA_I, _, _, _),         /* tkill */
    [202] = SA(_, SA_I, SA_U, _, _),         /* futex(uaddr, int op, u32 val, ...) */
    [203] = SA(SA_I, SA_U, _, _, _),         /* sched_setaffinity(pid, unsigned len, mask) */
    [204] = SA(SA_I, SA_U, _, _, _),         /* sched_getaffinity */
    [213] = SA(SA_I, _, _, _, _),            /* epoll_create */
    [217] = SA(SA_U, _, SA_U, _, _),         /* getdents64 */
    [221] = SA(SA_I, _, _, SA_I, _),         /* fadvise64 */
    [222] = SA(SA_I, _, _, _, _),            /* timer_create(clockid) */
    [223] = SA(SA_I, SA_I, _, _, _),         /* timer_settime */
    [224] = SA(SA_I, _, _, _, _),            /* timer_gettime */
    [225] = SA(SA_I, _, _, _, _),            /* timer_getoverrun */
    [226] = SA(SA_I, _, _, _, _),            /* timer_delete */
    [227] = SA(SA_I, _, _, _, _),            /* clock_settime */
    [228] = SA(SA_I, _, _, _, _),            /* clock_gettime */
    [229] = SA(SA_I, _, _, _, _),            /* clock_getres */
    [230] = SA(SA_I, SA_I, _, _, _),         /* clock_nanosleep */
    [231] = SA(SA_I, _, _, _, _),            /* exit_group */
    [232] = SA(SA_I, _, SA_I, SA_I, _),      /* epoll_wait(epfd, ev, int max, int timeout) */
    [233] = SA(SA_I, SA_I, SA_I, _, _),      /* epoll_ctl */
    [234] = SA(SA_I, SA_I, SA_I, _, _),      /* tgkill */
    [247] = SA(SA_I, SA_I, _, SA_I, _),      /* waitid */
    [254] = SA(SA_I, _, SA_U, _, _),         /* inotify_add_watch */
    [255] = SA(SA_I, SA_I, _, _, _),         /* inotify_rm_watch */
    [257] = SA(SA_I, _, SA_I, SA_U, _),      /* openat(int dfd, path, int flags, umode_t) */
    [258] = SA(SA_I, _, SA_U, _, _),         /* mkdirat */
    [259] = SA(SA_I, _, SA_U, SA_U, _),      /* mknodat */
    [260] = SA(SA_I, _, SA_U, SA_U, SA_I),   /* fchownat */
    [261] = SA(SA_I, _, _, _, _),            /* futimesat */
    [262] = SA(SA_I, _, _, SA_I, _),         /* newfstatat(int dfd, path, buf, int flag) */
    [263] = SA(SA_I, _, SA_I, _, _),         /* unlinkat */
    [264] = SA(SA_I, _, SA_I, _, _),         /* renameat */
    [265] = SA(SA_I, _, SA_I, _, SA_I),      /* linkat */
    [266] = SA(_, SA_I, _, _, _),            /* symlinkat(old, int newdfd, new) */
    [267] = SA(SA_I, _, _, SA_I, _),         /* readlinkat */
    [268] = SA(SA_I, _, SA_U, _, _),         /* fchmodat */
    [269] = SA(SA_I, _, SA_I, _, _),         /* faccessat */
    [270] = SA(SA_I, _, _, _, _),            /* pselect6(int n, ...) */
    [271] = SA(_, SA_U, _, _, _),            /* ppoll(fds, unsigned nfds, ...) */
    [275] = SA(SA_I, _, SA_I, _, _),         /* splice (flags: the sixth) */
    [276] = SA(SA_I, SA_I, _, SA_U, _),      /* tee */
    [277] = SA(SA_I, _, _, SA_U, _),         /* sync_file_range */
    [278] = SA(SA_I, _, _, SA_U, _),         /* vmsplice */
    [280] = SA(SA_I, _, _, SA_I, _),         /* utimensat */
    [281] = SA(SA_I, _, SA_I, SA_I, _),      /* epoll_pwait */
    [282] = SA(SA_I, _, _, _, _),            /* signalfd */
    [283] = SA(SA_I, SA_I, _, _, _),         /* timerfd_create */
    [284] = SA(SA_U, _, _, _, _),            /* eventfd */
    [285] = SA(SA_I, SA_I, _, _, _),         /* fallocate */
    [286] = SA(SA_I, SA_I, _, _, _),         /* timerfd_settime */
    [287] = SA(SA_I, _, _, _, _),            /* timerfd_gettime */
    [288] = SA(SA_I, _, _, SA_I, _),         /* accept4 */
    [289] = SA(SA_I, _, _, SA_I, _),         /* signalfd4 */
    [290] = SA(SA_U, SA_I, _, _, _),         /* eventfd2 */
    [291] = SA(SA_I, _, _, _, _),            /* epoll_create1 */
    [292] = SA(SA_U, SA_U, SA_I, _, _),      /* dup3 */
    [293] = SA(_, SA_I, _, _, _),            /* pipe2 */
    [294] = SA(SA_I, _, _, _, _),            /* inotify_init1 */
    [295] = SA(SA_U, _, _, _, _),            /* preadv */
    [296] = SA(SA_U, _, _, _, _),            /* pwritev */
    [297] = SA(SA_I, SA_I, SA_I, _, _),      /* rt_tgsigqueueinfo */
    [298] = SA(_, SA_I, SA_I, SA_I, _),      /* perf_event_open */
    [299] = SA(SA_I, _, SA_U, SA_U, _),      /* recvmmsg */
    [300] = SA(SA_U, SA_U, _, _, _),         /* fanotify_init */
    [302] = SA(SA_I, SA_U, _, _, _),         /* prlimit64 */
    [303] = SA(SA_I, _, _, _, SA_I),         /* name_to_handle_at */
    [306] = SA(SA_I, _, _, _, _),            /* syncfs */
    [307] = SA(SA_I, _, SA_U, SA_U, _),      /* sendmmsg */
    [308] = SA(SA_I, SA_I, _, _, _),         /* setns */
    [310] = SA(SA_I, _, _, _, _),            /* process_vm_readv */
    [311] = SA(SA_I, _, _, _, _),            /* process_vm_writev */
    [312] = SA(SA_I, SA_I, SA_I, _, _),      /* kcmp */
    [314] = SA(SA_I, _, SA_U, _, _),         /* sched_setattr */
    [315] = SA(SA_I, _, SA_U, SA_U, _),      /* sched_getattr */
    [316] = SA(SA_I, _, SA_I, _, SA_U),      /* renameat2 */
    [317] = SA(SA_U, SA_U, _, _, _),         /* seccomp */
    [318] = SA(_, _, SA_U, _, _),            /* getrandom */
    [319] = SA(_, SA_U, _, _, _),            /* memfd_create */
    [322] = SA(SA_I, _, _, _, SA_I),         /* execveat */
    [324] = SA(SA_I, SA_U, SA_I, _, _),      /* membarrier */
    [325] = SA(_, _, SA_I, _, _),            /* mlock2 */
    [326] = SA(SA_I, _, SA_I, _, _),         /* copy_file_range (flags: the sixth) */
    [327] = SA(SA_U, _, _, _, _),            /* preadv2 (flags: the sixth) */
    [328] = SA(SA_U, _, _, _, _),            /* pwritev2 */
    [329] = SA(_, _, _, SA_I, _),            /* pkey_mprotect */
    [331] = SA(SA_I, _, _, _, _),            /* pkey_free */
    [332] = SA(SA_I, _, SA_U, SA_U, _),      /* statx */
    [334] = SA(_, SA_U, SA_I, SA_U, _),      /* rseq */
    [424] = SA(SA_I, SA_I, _, SA_U, _),      /* pidfd_send_signal */
    [425] = SA(SA_U, _, _, _, _),            /* io_uring_setup */
    [426] = SA(SA_U, SA_U, SA_U, SA_U, _),   /* io_uring_enter */
    [427] = SA(SA_U, SA_U, _, SA_U, _),      /* io_uring_register */
    [428] = SA(SA_I, _, SA_U, _, _),         /* open_tree */
    [434] = SA(SA_I, SA_U, _, _, _),         /* pidfd_open */
    [436] = SA(SA_U, SA_U, SA_U, _, _),      /* close_range */
    [437] = SA(SA_I, _, _, _, _),            /* openat2 */
    [438] = SA(SA_I, SA_I, SA_U, _, _),      /* pidfd_getfd */
    [439] = SA(SA_I, _, SA_I, SA_I, _),      /* faccessat2 */
    [441] = SA(SA_I, _, SA_I, _, _),         /* epoll_pwait2 */
    [452] = SA(SA_I, _, SA_U, SA_U, _),      /* fchmodat2 */
};
#undef _

/* a1..a5 cut to their declared 32-bit types (the table above) */
static inline void sysargs32_fix(uint64_t nr, uint64_t *a1, uint64_t *a2, uint64_t *a3, uint64_t *a4, uint64_t *a5)
{
    if (nr >= sizeof SYSARGS32 / sizeof SYSARGS32[0]) return;
    uint16_t s = SYSARGS32[nr];
    if (!s) return;
    uint64_t *a[5] = { a1, a2, a3, a4, a5 };
    for (int i = 0; i < 5; i++, s >>= 2) {
        if ((s & 3) == SA_I) *a[i] = (uint64_t)(int64_t)(int32_t)(uint32_t)*a[i];
        else if ((s & 3) == SA_U) *a[i] = (uint64_t)(uint32_t)*a[i];
    }
}
