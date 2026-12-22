// WynlandOS - reboot, poweroff, halt (one program, by its name): people's
// programs closed first, what a live stick keeps saved (apps/persist: persistd, asked over its
// socket, waited for), the disks synced, then the kernel's reboot(2).
// Root's (CAP_SYS_BOOT), or a person's own account at the machine
// (kernel/syscall.c, SYS_reboot).
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

// ---- people's programs: asked to close (SIGTERM: a browser writes its
// profile), after 3 s made to. They used to run on through the save: with
// the memory full of them it took a minute, new ones still starting, and
// what they had not written was lost. A program started meanwhile is met on
// the next look.
#define MAX_PROC 4096
struct proc { int pid, ppid, uid; char keep; };
static struct proc g_p[MAX_PROC];
static int g_n;
static int g_asked[MAX_PROC], g_nasked;

// the desktop and what it stands on: ended, it would only be started again
static int part_of_desktop(const char *exe)
{
    static const char *const names[] = { "zerp2", "quickshell", "dbus-daemon", "pipewire", "pipewire-pulse",
                                         "wireplumber", "dconf-service" };
    const char *b = strrchr(exe, '/');
    b = b ? b + 1 : exe;
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
        if (!strcmp(b, names[i])) return 1;
    return 0;
}

static void look(void)
{
    g_n = 0;
    DIR *d = opendir("/proc");
    if (!d) return;
    for (struct dirent *e; g_n < MAX_PROC && (e = readdir(d)); ) {
        int pid = atoi(e->d_name);
        if (pid <= 0) continue;
        char path[64], line[256], exe[256];
        snprintf(path, sizeof path, "/proc/%d/status", pid);
        FILE *f = fopen(path, "re");
        if (!f) continue;
        struct proc p = { .pid = pid, .uid = -1 };
        char state = 0;
        while (fgets(line, sizeof line, f)) {
            sscanf(line, "State: %c", &state);
            sscanf(line, "PPid: %d", &p.ppid);
            sscanf(line, "Uid: %d", &p.uid);
        }
        fclose(f);
        if (state == 'Z' || state == 'X') continue;
        snprintf(path, sizeof path, "/proc/%d/exe", pid);
        ssize_t n = readlink(path, exe, sizeof exe - 1);
        exe[n > 0 ? n : 0] = 0;
        p.keep = pid == getpid() || part_of_desktop(exe);
        g_p[g_n++] = p;
    }
    closedir(d);
    // and whatever a kept one was started by
    for (int again = 1; again; ) {
        again = 0;
        for (int i = 0; i < g_n; i++)
            for (int k = 0; g_p[i].keep && k < g_n; k++)
                if (g_p[k].pid == g_p[i].ppid && !g_p[k].keep) g_p[k].keep = again = 1;
    }
}

// a look; the signal to every program of a person's account (SIGTERM once
// to each). How many there still are.
static int signal_programs(int sig)
{
    int left = 0;
    look();
    for (int i = 0; i < g_n; i++) {
        if (g_p[i].keep || g_p[i].uid < 1000 || g_p[i].uid == 65534) continue;
        int k = 0;
        if (sig == SIGTERM) while (k < g_nasked && g_asked[k] != g_p[i].pid) k++;
        if (sig == SIGTERM && k < g_nasked) { left++; continue; }
        if (kill(g_p[i].pid, sig) < 0) continue;              // (gone, or not ours to end)
        left++;
        if (sig == SIGTERM && g_nasked < MAX_PROC) g_asked[g_nasked++] = g_p[i].pid;
    }
    return left;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void close_programs(void)
{
    double t0 = now();
    int left;
    while ((left = signal_programs(SIGTERM)) && now() - t0 < 3) usleep(50000);
    int forced = left;
    while (left && now() - t0 < 6) { left = signal_programs(SIGKILL); usleep(20000); }
    fprintf(stderr, "programs closed: %d asked, %d made to, %d left, %.1f s\n", g_nasked, forced, left, now() - t0);
}

// persistd's "save": nothing to do when it is not running (not a live
// stick); at most 3 minutes -- a stick that hangs must not keep the
// machine from turning off
static void save_first(void)
{
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    static const char name[] = "\0persistd";
    memcpy(a.sun_path, name, sizeof name - 1);
    if (connect(s, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + sizeof name - 1)) < 0) {
        close(s);
        return;
    }
    struct timeval tv = { 180, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    fprintf(stderr, "saving to the stick...\n");
    if (write(s, "save", 4) == 4) {
        char buf[256];
        ssize_t n = read(s, buf, sizeof buf - 1);
        if (n > 0) { buf[n] = 0; fprintf(stderr, "persist: %s", buf); }
    }
    close(s);
}

int main(int argc, char **argv)
{
    const char *me = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    (void)argc;
    int cmd = !strcmp(me, "reboot") ? RB_AUTOBOOT : RB_POWER_OFF;
    // the terminal it was typed in may be among what it closes
    signal(SIGHUP, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    setpriority(PRIO_PROCESS, 0, -20);     // (root's; before the crowd it is there to end)
    close_programs();
    save_first();
    sync();
    reboot(cmd);
    fprintf(stderr, "%s: %s\n", me, strerror(errno));
    return 1;
}
