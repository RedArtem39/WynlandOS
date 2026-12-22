/*
 * WynlandOS - ary: do it as root (our sudo).
 *
 *   ary CMD [ARGS...]   run one command as root
 *   ary -s              a root shell ($SHELL, else fish)
 *   ary -S ...          the password from stdin, not the terminal
 *
 * Administrators -- the members of the "wheel" group -- become root with
 * their OWN password, as on Ubuntu or macOS; root itself has none (its
 * account is locked; su, with root's own password, is another program).
 * ary is setuid root, as sudo is -- a process cannot become root by itself,
 * only be started so: it checks the password against /etc/shadow, then
 * makes itself root for real and execs the command. The command gets the
 * system's PATH, not the caller's.
 *
 * Copyright (C) 2026 Red_Artem39. GPL-2.0-or-later.
 * Build: tools/stage_base.sh
 */
#define _GNU_SOURCE
#include "../accounts/accounts.h"

#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int i = 1;
    bool from_stdin = false, shell = false, help = false;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-S")) from_stdin = true;
        else if (!strcmp(argv[i], "-s")) shell = true;
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) help = true;
        else { fprintf(stderr, "ary: unknown option %s (ary --help)\n", argv[i]); return 2; }
    }
    if (help || (i >= argc) != shell) {        /* a shell or a command: one of them */
        printf("usage: ary [-S] CMD [ARGS...] | ary [-S] -s\n"
               "Members of the '%s' group run CMD (-s: a shell) as root with their own password.\n", ACCT_ADMIN_GROUP);
        return help ? 0 : 1;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "ary: not installed setuid root\n");
        return 1;
    }
    uid_t real = getuid();
    if (real != 0) {
        struct passwd *pw = getpwuid(real);
        if (!pw) { fprintf(stderr, "ary: who are you?\n"); return 1; }
        char user[64];
        snprintf(user, sizeof user, "%s", pw->pw_name);
        if (!acct_in_group(user, ACCT_ADMIN_GROUP)) {
            fprintf(stderr, "ary: %s is not an administrator (not in the '%s' group)\n", user, ACCT_ADMIN_GROUP);
            return 1;
        }
        char prompt[96], pwd[256];
        snprintf(prompt, sizeof prompt, "[ary] password for %s: ", user);
        acct_ask(prompt, pwd, sizeof pwd, from_stdin);
        bool ok = acct_check_password(user, pwd);
        explicit_bzero(pwd, sizeof pwd);
        if (!ok) { fprintf(stderr, "ary: incorrect password\n"); return 1; }
    }
    /* root for real: real, effective and saved ids, root's groups */
    if (setgroups(0, NULL) < 0 || setresgid(0, 0, 0) < 0 || setresuid(0, 0, 0) < 0) {
        fprintf(stderr, "ary: could not become root: %s\n", strerror(errno));
        return 1;
    }
    acct_clean_env();
    setenv("PATH", ACCT_PATH, 1);
    setenv("USER", "root", 1);
    setenv("LOGNAME", "root", 1);
    setenv("HOME", "/root", 1);
    if (shell) {
        const char *sh = getenv("SHELL");
        if (!sh || access(sh, X_OK)) sh = "/usr/bin/fish";
        execl(sh, sh, (char *)NULL);
        perror(sh);
        return 127;
    }
    execvp(argv[i], argv + i);
    fprintf(stderr, "ary: %s: %s\n", argv[i], strerror(errno));
    return 127;
}
