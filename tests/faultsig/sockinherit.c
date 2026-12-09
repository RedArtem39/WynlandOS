/* WynlandOS - how Wine starts a process (dlls/ntdll/unix/process.c), step by step:
 *   a "server" holds a unix connection C to the parent;
 *   parent: socketpair sp, SO_PASSCRED on sp[0], sp[1] sent to the server
 *   over C (SCM_RIGHTS), sp[1] closed, then fork -> fork -> exec of itself
 *   with WS=<sp[0]> in the environment;
 *   the new image: a failed execve first (Wine's preloader is missing),
 *   F_SETFD CLOEXEC on the fd, recvmsg (server's fd + SCM_CREDENTIALS),
 *   then sendmsg of a pipe end (SCM_RIGHTS) -- the one that failed with
 *   EBADF under Wine;
 *   server: gets sp[1] from C, sends a pipe end on it, gets the child's.
 * Three rounds: a plain exec; through a "#!/bin/sh -e" script (Wine's
 * WINELOADER=/usr/bin/wine64 is one); that plus setsid, /dev/null on
 * stdin/stdout and the socket on a high fd, as Wine's grandchild.
 * Build: gcc -O1 -w -o sockinherit sockinherit.c
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/un.h>

static int send_fd(int s, int fd, int tag) {
    char buf[CMSG_SPACE(sizeof(int))];
    struct iovec io = { &tag, sizeof tag };
    struct msghdr m = { 0 };
    m.msg_iov = &io; m.msg_iovlen = 1;
    m.msg_control = buf; m.msg_controllen = sizeof buf;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(int));
    return (int)sendmsg(s, &m, 0);
}

static int recv_fd(int s, int *tag, int *pid) {
    char buf[256];
    struct iovec io = { tag, sizeof *tag };
    struct msghdr m = { 0 };
    m.msg_iov = &io; m.msg_iovlen = 1;
    m.msg_control = buf; m.msg_controllen = sizeof buf;
    int fd = -1;
    if (recvmsg(s, &m, MSG_CMSG_CLOEXEC) <= 0) return -2;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET) continue;
        if (c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof(int));
        else if (c->cmsg_type == SCM_CREDENTIALS && pid) *pid = ((struct ucred *)CMSG_DATA(c))->pid;
    }
    return fd;
}

static int child(void) {
    int fd = atoi(getenv("WS"));
    char *nargv[] = { "/nonexistent-preloader", 0 };
    execv(nargv[0], nargv);                      /* fails, as Wine's preloader does here */
    printf("  child: fd %d, after a failed execve: fcntl %d\n", fd, fcntl(fd, F_GETFD));
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) { printf("  FAIL child: F_SETFD: %s\n", strerror(errno)); return 1; }
    int tag = 0, spid = 0;
    int rfd = recv_fd(fd, &tag, &spid);
    printf("  %s child: recvmsg gave fd %d, tag %d, server pid %d\n", rfd >= 0 && tag == 1234 ? "ok  " : "FAIL", rfd, tag, spid);
    int p[2];
    if (pipe(p)) return 1;
    int r = send_fd(fd, p[1], 5678);
    printf("  %s child: sendmsg of a pipe end: %d (%s)\n", r == sizeof(int) ? "ok  " : "FAIL", r, r < 0 ? strerror(errno) : "");
    return !(rfd >= 0 && r == sizeof(int));
}

static int round_(const char *self, int how) {
    int c[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, c);           /* C: parent <-> server */
    pid_t srv = fork();
    if (srv == 0) {
        close(c[0]);
        int one = 1; setsockopt(c[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
        int tag = 0;
        int nsock = recv_fd(c[1], &tag, 0);           /* sp[1] */
        printf("  %s server: got the process socket, fd %d (tag %d)\n", nsock >= 0 ? "ok  " : "FAIL", nsock, tag);
        int p[2];
        if (pipe(p)) _exit(1);
        int r = send_fd(nsock, p[0], 1234);
        printf("  %s server: sent it a pipe end: %d\n", r == sizeof(int) ? "ok  " : "FAIL", r);
        int t2 = 0;
        int got = recv_fd(nsock, &t2, 0);
        printf("  %s server: got the child's fd %d (tag %d)\n", got >= 0 && t2 == 5678 ? "ok  " : "FAIL", got, t2);
        _exit(got >= 0 ? 0 : 1);
    }
    close(c[1]);
    int sp[2];
    socketpair(PF_UNIX, SOCK_STREAM, 0, sp);
    int one = 1; setsockopt(sp[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
    send_fd(c[0], sp[1], 1);
    close(sp[1]);
    pid_t k = fork();
    if (k == 0) {
        if (fork() == 0) {
            int fd = sp[0];
            if (how == 2) {
                setsid();
                int nul = open("/dev/null", O_RDWR);
                dup2(nul, 0); dup2(nul, 1); close(nul);
                dup2(fd, 37); close(fd); fd = 37;
                dup2(2, 1);                       /* (the report still goes out) */
            }
            char env[32]; snprintf(env, sizeof env, "WS=%d", fd); putenv(env);
            if (how >= 1) {
                char sc[] = "/tmp/si-wrap-XXXXXX";
                int sf = mkstemp(sc);
                dprintf(sf, "#!/bin/sh -e\n\nexec %s child\n", self);
                close(sf);
                chmod(sc, 0755);
                execv(sc, (char *[]){ sc, 0 });
                printf("  FAIL exec of the script: %s\n", strerror(errno));
                _exit(1);
            }
            execv(self, (char *[]){ (char *)self, "child", 0 });
            printf("  FAIL exec: %s\n", strerror(errno));
            _exit(1);
        }
        _exit(0);
    }
    close(sp[0]);
    waitpid(k, 0, 0);
    int st = 1;
    waitpid(srv, &st, 0);
    usleep(300000);
    close(c[0]);
    return !(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int main(int argc, char **argv) {
    setvbuf(stdout, 0, _IONBF, 0);
    if (argc > 1 && !strcmp(argv[1], "child")) return child();
    char self[512];
    ssize_t l = readlink("/proc/self/exe", self, sizeof self - 1);
    if (l <= 0) { printf("FAIL readlink\n"); return 1; }
    self[l] = 0;
    const char *nm[3] = { "plain exec", "through a #!/bin/sh -e script", "script + setsid + /dev/null stdio + fd 37" };
    int bad = 0;
    for (int how = 0; how < 3; how++) {
        printf("== %s\n", nm[how]);
        bad += round_(self, how);
    }
    printf(bad ? "sockinherit: %d FAILED\n" : "sockinherit: all passed\n", bad);
    return bad != 0;
}
