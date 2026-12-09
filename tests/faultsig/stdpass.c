/* WynlandOS - stdin/stdout/stderr passed over a unix socket (SCM_RIGHTS),
 * as Wine hands a console program's std handles to its server; run it with
 * stdin left as the console. "wine cmd" died of EBADF here.
 * Build: gcc -O1 -o stdpass stdpass.c
 */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    int sv[2], bad = 0;
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    for (int fd = 0; fd < 3; fd++) {
        char buf[CMSG_SPACE(sizeof(int))], rb[256];
        int tag = fd;
        struct iovec io = { &tag, sizeof tag };
        struct msghdr m = { 0 };
        m.msg_iov = &io; m.msg_iovlen = 1; m.msg_control = buf; m.msg_controllen = sizeof buf;
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fd, sizeof(int));
        int r = (int)sendmsg(sv[0], &m, 0);
        int got = -1;
        if (r > 0) {
            struct msghdr q = { 0 };
            int t2;
            struct iovec io2 = { &t2, sizeof t2 };
            q.msg_iov = &io2; q.msg_iovlen = 1; q.msg_control = rb; q.msg_controllen = sizeof rb;
            if (recvmsg(sv[1], &q, 0) > 0)
                for (struct cmsghdr *k = CMSG_FIRSTHDR(&q); k; k = CMSG_NXTHDR(&q, k))
                    if (k->cmsg_type == SCM_RIGHTS) memcpy(&got, CMSG_DATA(k), sizeof(int));
        }
        struct stat st;
        int ok = r > 0 && got >= 0 && fstat(got, &st) == 0;
        printf("  %s fd %d (%s): sendmsg %d%s%s, received as fd %d\n", ok ? "ok  " : "FAIL", fd,
               isatty(fd) ? "a tty" : "not a tty", r, r < 0 ? " " : "", r < 0 ? strerror(errno) : "", got);
        bad += !ok;
    }
    printf(bad ? "stdpass: %d FAILED\n" : "stdpass: all passed\n", bad);
    return bad != 0;
}
