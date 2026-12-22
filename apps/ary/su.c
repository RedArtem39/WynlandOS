/*
 * WynlandOS - su: become another user, with THAT user's password.
 *
 *   su [USER]           their shell (USER: root when not given)
 *   su - [USER]         the same as a login: their home, a clean environment
 *   su [-] -c CMD [USER]  one command instead of the shell
 *
 * Root's account is locked until it gets a password (ary passwd root), as
 * on Ubuntu; ary -- your own password, the "wheel" group -- is the way to
 * root without one. Root itself is asked nothing. Setuid root.
 *
 * Copyright (C) 2026 Red_Artem39. GPL-2.0-or-later.
 */
#define _GNU_SOURCE
#include "../accounts/accounts.h"

#include <errno.h>
#include <grp.h>
#include <libgen.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    bool login = false, opts = true;
    const char *cmd = NULL, *name = NULL;
    for (int i = 1; i < argc; i++) {
        if (opts && (!strcmp(argv[i], "-") || !strcmp(argv[i], "-l") || !strcmp(argv[i], "--login"))) login = true;
        else if (opts && !strcmp(argv[i], "-c") && i + 1 < argc) cmd = argv[++i];
        else if (opts && !strcmp(argv[i], "--")) opts = false;
        else if ((opts && argv[i][0] == '-') || name) {
            fprintf(stderr, "usage: su [-] [-c CMD] [USER]\n");
            return 2;
        } else name = argv[i];
    }
    if (!name) name = "root";
    if (geteuid() != 0) { fprintf(stderr, "su: not installed setuid root\n"); return 1; }

    struct passwd *pw = getpwnam(name);
    if (!pw) { fprintf(stderr, "su: no user %s\n", name); return 1; }
    char user[64], home[256], shell[256];
    snprintf(user, sizeof user, "%s", pw->pw_name);
    snprintf(home, sizeof home, "%s", pw->pw_dir);
    snprintf(shell, sizeof shell, "%s", pw->pw_shell && *pw->pw_shell ? pw->pw_shell : "/bin/sh");
    const uid_t uid = pw->pw_uid;
    const gid_t gid = pw->pw_gid;

    if (getuid() != 0) {
        if (!acct_has_password(user)) {
            if (uid == 0) fprintf(stderr, "su: root has no password, its account is locked. An administrator\n"
                                          "    can set one (ary passwd root) -- or use ary -s, with your own\n");
            else fprintf(stderr, "su: the account %s has no password (locked)\n", user);
            return 1;
        }
        char prompt[96], pwd[256];
        snprintf(prompt, sizeof prompt, "[su] password for %s: ", user);
        acct_ask(prompt, pwd, sizeof pwd, !isatty(0));
        bool ok = acct_check_password(user, pwd);
        explicit_bzero(pwd, sizeof pwd);
        if (!ok) { fprintf(stderr, "su: incorrect password\n"); return 1; }
    }
    if (initgroups(user, gid) < 0 || setresgid(gid, gid, gid) < 0 || setresuid(uid, uid, uid) < 0) {
        fprintf(stderr, "su: could not become %s: %s\n", user, strerror(errno));
        return 1;
    }
    if (login) {
        char *term = getenv("TERM"), *lang = getenv("LANG");
        term = term ? strdup(term) : NULL;
        lang = lang ? strdup(lang) : NULL;
        clearenv();
        if (term) setenv("TERM", term, 1);
        if (lang) setenv("LANG", lang, 1);
        if (chdir(home) < 0 && chdir("/") < 0) perror(home);
    } else acct_clean_env();
    setenv("PATH", ACCT_PATH, 1);
    setenv("HOME", home, 1);
    setenv("SHELL", shell, 1);
    setenv("USER", user, 1);
    setenv("LOGNAME", user, 1);

    char base[256], arg0[260];
    snprintf(base, sizeof base, "%s", shell);
    snprintf(arg0, sizeof arg0, "%s%s", login ? "-" : "", basename(base));
    if (cmd) execl(shell, arg0, "-c", cmd, (char *)NULL);
    else execl(shell, arg0, (char *)NULL);
    fprintf(stderr, "su: %s: %s\n", shell, strerror(errno));
    return 127;
}
