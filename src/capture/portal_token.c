/* portal_token.c — portal restore token: ~/.config/parsec-linux-host/portal-<output>.token.
 * Owner: capture. Write: atomic temp file (0600, O_NOFOLLOW) + rename, pre-existing symlinks refused. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cap_internal.h"

static int token_path(const char *out, char *p, size_t n)
{
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    char dir[400], nm[PLH_NAME_MAX];
    snprintf(nm, sizeof nm, "%s", out);
    for (char *c = nm; *c; c++) if (*c == '/' || *c == ' ') *c = '_';
    int r;
    if (x && *x) r = snprintf(dir, sizeof dir, "%s/parsec-linux-host", x);
    else if (h && *h) r = snprintf(dir, sizeof dir, "%s/.config/parsec-linux-host", h);
    else return -1;
    if (r < 0 || (size_t)r >= sizeof dir) return -1;
    r = snprintf(p, n, "%s/portal-%s.token", dir, nm);
    if (r < 0 || (size_t)r >= n) return -1;
    return 0;
}

int cap_token_load(const char *out, char *tok, size_t n)
{
    char p[512];
    if (token_path(out, p, sizeof p) < 0) return 0;
    int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    FILE *f = fdopen(fd, "r");
    if (!f) { close(fd); return 0; }
    if (!fgets(tok, (int)n, f)) tok[0] = 0;
    fclose(f);
    tok[strcspn(tok, "\r\n")] = 0;
    return tok[0] != 0;
}

/* 0 = written, <0 = refused or failed */
int cap_token_save(const char *out, const char *tok)
{
    static unsigned seq;
    char p[512], d[512], par[512], tmp[560];
    if (token_path(out, p, sizeof p) < 0) return -1;
    snprintf(d, sizeof d, "%s", p);
    char *sl = strrchr(d, '/');
    if (!sl) return -1;
    *sl = 0;
    snprintf(par, sizeof par, "%s", d);
    sl = strrchr(par, '/');
    if (sl && sl != par) {
        *sl = 0;
        mkdir(par, 0700);
    }
    mkdir(d, 0700);

    struct stat st;
    if (lstat(p, &st) == 0 && !S_ISREG(st.st_mode)) return -1; /* refuse pre-existing symlink or non-regular file */

    int fd = -1;
    for (int tries = 0; tries < 64; tries++) {
        int r = snprintf(tmp, sizeof tmp, "%s/.portal-tmp-%ld-%u", d, (long)getpid(), seq++);
        if (r < 0 || (size_t)r >= sizeof tmp) return -1;
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) break;
        if (errno != EEXIST) return -1;
    }
    if (fd < 0) return -1;
    if (fchmod(fd, 0600) < 0) { close(fd); unlink(tmp); return -1; }
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return -1; }
    int werr = fprintf(f, "%s\n", tok) < 0;
    if (fclose(f) != 0 || werr) { unlink(tmp); return -1; }
    if (lstat(p, &st) == 0 && !S_ISREG(st.st_mode)) { unlink(tmp); return -1; }
    if (rename(tmp, p) < 0) { unlink(tmp); return -1; }
    return 0;
}
