/*
 * clip_service.c — service 0x05 "clipboard" of the plh-bridge daemon.
 *
 * Event-driven bidirectional clipboard sync between subscribed clients (e.g. plh-clipsync.exe
 * under Wine) and the Linux Wayland clipboard (wl-paste --watch / wl-copy), supporting
 * UTF-8 text, PNG images, and Windows CF_DIB (converted to/from image/bmp).
 *
 * Never blocks the single-threaded plh-bridge epoll loop:
 *  - Linux -> Wine notifications arrive via a non-blocking pipe from `wl-paste --watch`.
 *  - Clipboard reads (`wl-paste`) and writes (`wl-copy`) run on a dedicated worker thread
 *    with bounded timeouts and notify the main loop via an eventfd.
 *  - Echo loops are prevented via 64-bit FNV-1a fingerprint deduplication (format + size + hash).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "plh_bridge.h"

#define MOD "clipboard"

#define CLIP_MAX_SUBS          8
#define CLIP_MAX_REAP          16
#define CLIP_CMD_TIMEOUT_MS    2000
#define CLIP_MIME_MAX_BYTES    8192
#define CLIP_BMP_HDR_SIZE      14u
#define CLIP_DIB_ECHO_NS       250000000ull /* 250 ms guard for compositor BMP->PNG conversion */

struct clip_fp {
    int      valid;
    uint32_t format;
    uint32_t size;
    uint64_t hash;
};

/* ---- main-loop state (accessed only on the plh-bridge epoll thread) ---- */
static struct plh_client *subs[CLIP_MAX_SUBS];
static int                nsubs;
static uint32_t           clip_seq;
static struct clip_fp     last_fp;
static uint64_t           last_set_ns;
static uint32_t           last_set_format;

static int                watch_fd = -1;
static pid_t              watch_pid = -1;
static int                result_efd = -1;

/* ---- worker-thread state (protected by worker_mu) ---- */
static pthread_mutex_t    worker_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t     worker_cv = PTHREAD_COND_INITIALIZER;
static pthread_t          worker_tid;
static int                worker_started;
static int                worker_stop;

static int                want_read;

static int                has_write;
static uint32_t           write_fmt;
static uint8_t           *write_buf;
static uint32_t           write_len;

static int                has_result;
static uint32_t           result_fmt;
static uint8_t           *result_buf;
static uint32_t           result_len;

static pid_t              reap_pids[CLIP_MAX_REAP];
static int                nreap_pids;

/* ------------------------------------------------------------------ helpers */
static uint64_t clip_hash(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static struct clip_fp make_fp(uint32_t format, const void *data, uint32_t size)
{
    struct clip_fp fp;
    fp.valid = 1;
    fp.format = format;
    fp.size = size;
    fp.hash = clip_hash(data, size);
    return fp;
}

static int fp_equal(const struct clip_fp *a, const struct clip_fp *b)
{
    return a->valid && b->valid &&
           a->format == b->format &&
           a->size == b->size &&
           a->hash == b->hash;
}

static int linux_clip_enabled(void)
{
    const char *dis = getenv("PLH_CLIP_DISABLE");
    if (dis && strcmp(dis, "1") == 0)
        return 0;
    const char *wd = getenv("WAYLAND_DISPLAY");
    return wd && *wd;
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/* Build a 14-byte BITMAPFILEHEADER for a CF_DIB payload (BITMAPINFOHEADER/CORE + pixels). */
static int build_bmp_file_header(const uint8_t *dib, uint32_t dib_size, uint8_t out[CLIP_BMP_HDR_SIZE])
{
    if (dib_size < 12u)
        return -1;
    uint32_t bi_size = read_le32(dib);
    if (bi_size < 12u || bi_size > dib_size)
        return -1;

    uint32_t color_table = 0;
    uint32_t masks = 0;

    if (bi_size == 12u) {
        /* BITMAPCOREHEADER (OS/2 1.x) */
        uint16_t bpp = read_le16(dib + 10);
        if (bpp <= 8u)
            color_table = (1u << bpp) * 3u;
    } else if (bi_size >= 40u && dib_size >= 40u) {
        /* BITMAPINFOHEADER / V2 / V3 / V4 / V5 */
        uint16_t bpp = read_le16(dib + 14);
        uint32_t compression = read_le32(dib + 16);
        uint32_t clr_used = read_le32(dib + 32);

        if (clr_used > 0u) {
            if (clr_used > (dib_size / 4u))
                return -1;
            color_table = clr_used * 4u;
        } else if (bpp <= 8u) {
            color_table = (1u << bpp) * 4u;
        }

        /* For classic 40-byte BITMAPINFOHEADER, bitfield masks follow the header. */
        if (bi_size == 40u) {
            if (compression == 3u) /* BI_BITFIELDS */
                masks = 12u;
            else if (compression == 6u) /* BI_ALPHABITFIELDS */
                masks = 16u;
        }
    }

    uint64_t total_size = (uint64_t)CLIP_BMP_HDR_SIZE + (uint64_t)dib_size;
    uint64_t off_bits = (uint64_t)CLIP_BMP_HDR_SIZE + (uint64_t)bi_size + (uint64_t)masks + (uint64_t)color_table;
    if (total_size > UINT32_MAX)
        return -1;
    if (off_bits > total_size)
        off_bits = (uint64_t)CLIP_BMP_HDR_SIZE + (uint64_t)bi_size;

    memset(out, 0, CLIP_BMP_HDR_SIZE);
    out[0] = 'B';
    out[1] = 'M';
    write_le32(out + 2, (uint32_t)total_size);
    write_le32(out + 10, (uint32_t)off_bits);
    return 0;
}

static int is_worker_stopping(void)
{
    int s;
    pthread_mutex_lock(&worker_mu);
    s = worker_stop;
    pthread_mutex_unlock(&worker_mu);
    return s;
}

/* Reap a child PID with a short bounded grace period before SIGKILL. */
static void reap_pid_bounded(pid_t pid, int grace_ms)
{
    if (pid <= 0)
        return;
    uint64_t deadline = plh_now_ns() + (uint64_t)grace_ms * 1000000ull;
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD))
            return;
        if (plh_now_ns() >= deadline)
            break;
        struct timespec ts = { 0, 5000000L }; /* 5 ms */
        nanosleep(&ts, NULL);
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
}

static void reset_child_signals(void)
{
    signal(SIGPIPE, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
}

/* Run a command (no shell) and capture stdout up to max_bytes with a bounded timeout.
 * Returns 0 on clean exit(0) within max_bytes, -1 otherwise. */
static int run_cmd_capture(char *const argv[], uint8_t **out_buf, size_t *out_len,
                           size_t max_bytes, int timeout_ms, int *truncated)
{
    *out_buf = NULL;
    *out_len = 0;
    if (truncated)
        *truncated = 0;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2)
                close(devnull);
        }
        dup2(pfd[1], STDOUT_FILENO);
        reset_child_signals();
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0)
        fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    size_t cap = 4096;
    if (cap > max_bytes + 1)
        cap = max_bytes + 1;
    uint8_t *buf = malloc(cap);
    if (!buf) {
        close(pfd[0]);
        kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
            ;
        return -1;
    }

    size_t len = 0;
    int kill_child = 0;
    uint64_t deadline = plh_now_ns() + (uint64_t)timeout_ms * 1000000ull;

    for (;;) {
        if (is_worker_stopping()) {
            kill_child = 1;
            break;
        }
        uint64_t now = plh_now_ns();
        if (now >= deadline) {
            kill_child = 1;
            break;
        }
        int rem_ms = (int)((deadline - now) / 1000000ull);
        if (rem_ms > 200)
            rem_ms = 200;
        if (rem_ms < 1)
            rem_ms = 1;

        struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
        int pr = poll(&pf, 1, rem_ms);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            kill_child = 1;
            break;
        }
        if (pr == 0)
            continue;

        if (pf.revents & (POLLIN | POLLHUP)) {
            for (;;) {
                if (len == cap) {
                    if (len > max_bytes) {
                        if (truncated)
                            *truncated = 1;
                        kill_child = 1;
                        break;
                    }
                    size_t ncap = cap * 2;
                    if (ncap > max_bytes + 1)
                        ncap = max_bytes + 1;
                    uint8_t *nb = realloc(buf, ncap);
                    if (!nb) {
                        kill_child = 1;
                        break;
                    }
                    buf = nb;
                    cap = ncap;
                }
                ssize_t n = read(pfd[0], buf + len, cap - len);
                if (n > 0) {
                    len += (size_t)n;
                    if (len > max_bytes) {
                        if (truncated)
                            *truncated = 1;
                        kill_child = 1;
                        break;
                    }
                } else if (n == 0) {
                    goto eof;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK)
                        break;
                    if (errno == EINTR)
                        continue;
                    kill_child = 1;
                    break;
                }
            }
            if (kill_child)
                break;
        } else if (pf.revents & (POLLERR | POLLNVAL)) {
            kill_child = 1;
            break;
        }
    }

eof:
    close(pfd[0]);
    if (kill_child)
        kill(pid, SIGKILL);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;

    if (kill_child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(buf);
        return -1;
    }

    *out_buf = buf;
    *out_len = len;
    return 0;
}

/* Run a command (no shell) feeding optional hdr + data to stdin, stdout/stderr -> /dev/null. */
static int run_cmd_feed(char *const argv[], const void *hdr, size_t hdr_len,
                        const void *data, size_t data_len, int timeout_ms)
{
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2)
                close(devnull);
        }
        dup2(pfd[0], STDIN_FILENO);
        reset_child_signals();
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[0]);
    int fl = fcntl(pfd[1], F_GETFL, 0);
    if (fl >= 0)
        fcntl(pfd[1], F_SETFL, fl | O_NONBLOCK);

    const uint8_t *parts[2] = { hdr, data };
    size_t lens[2] = { hdr_len, data_len };
    int ok = 1;
    uint64_t deadline = plh_now_ns() + (uint64_t)timeout_ms * 1000000ull;

    for (int pi = 0; pi < 2 && ok; pi++) {
        size_t off = 0;
        while (off < lens[pi]) {
            if (is_worker_stopping() || plh_now_ns() >= deadline) {
                ok = 0;
                break;
            }
            uint64_t now = plh_now_ns();
            int rem_ms = (int)((deadline - now) / 1000000ull);
            if (rem_ms > 200)
                rem_ms = 200;
            if (rem_ms < 1)
                rem_ms = 1;

            struct pollfd pf = { .fd = pfd[1], .events = POLLOUT };
            int pr = poll(&pf, 1, rem_ms);
            if (pr < 0) {
                if (errno == EINTR)
                    continue;
                ok = 0;
                break;
            }
            if (pr == 0)
                continue;
            if (pf.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                ok = 0;
                break;
            }
            ssize_t w = write(pfd[1], parts[pi] + off, lens[pi] - off);
            if (w > 0) {
                off += (size_t)w;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                continue;
            } else {
                ok = 0;
                break;
            }
        }
    }

    close(pfd[1]);

    if (!ok) {
        reap_pid_bounded(pid, 50);
        return -1;
    }

    /* Wait for direct child (wl-copy forks its own selection holder and exits quickly). */
    int st = 0;
    for (;;) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid)
            return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
        if (r < 0 && errno == ECHILD)
            return 0;
        if (is_worker_stopping() || plh_now_ns() >= deadline) {
            reap_pid_bounded(pid, 0);
            return -1;
        }
        struct timespec ts = { 0, 5000000L }; /* 5 ms */
        nanosleep(&ts, NULL);
    }
}

/* ------------------------------------------------------------------ worker jobs */
static void worker_do_write(uint32_t fmt, const uint8_t *data, uint32_t len)
{
    if (fmt == PLH_CLIP_FMT_TEXT) {
        if (len == 0) {
            char *argv[] = { "wl-copy", "--clear", NULL };
            run_cmd_feed(argv, NULL, 0, NULL, 0, CLIP_CMD_TIMEOUT_MS);
        } else {
            char *argv[] = { "wl-copy", "--type", "text/plain;charset=utf-8", NULL };
            run_cmd_feed(argv, NULL, 0, data, len, CLIP_CMD_TIMEOUT_MS);
        }
    } else if (fmt == PLH_CLIP_FMT_PNG) {
        char *argv[] = { "wl-copy", "--type", "image/png", NULL };
        run_cmd_feed(argv, NULL, 0, data, len, CLIP_CMD_TIMEOUT_MS);
    } else if (fmt == PLH_CLIP_FMT_DIB) {
        uint8_t bmp_hdr[CLIP_BMP_HDR_SIZE];
        if (build_bmp_file_header(data, len, bmp_hdr) == 0) {
            char *argv[] = { "wl-copy", "--type", "image/bmp", NULL };
            run_cmd_feed(argv, bmp_hdr, sizeof bmp_hdr, data, len, CLIP_CMD_TIMEOUT_MS);
        }
    }
}

static void worker_post_result(uint32_t fmt, uint8_t *buf, uint32_t len)
{
    pthread_mutex_lock(&worker_mu);
    free(result_buf);
    result_buf = buf;
    result_len = len;
    result_fmt = fmt;
    has_result = 1;
    int efd = result_efd;
    pthread_mutex_unlock(&worker_mu);

    if (efd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(efd, &one, sizeof one);
        (void)r;
    }
}

static int clip_images_enabled(void)
{
    const char *v = getenv("PLH_CLIP_IMAGES");
    return !v || strcmp(v, "0") != 0;
}

static void worker_do_read(void)
{
    uint8_t *mime_raw = NULL;
    size_t mime_len = 0;
    int trunc = 0;
    char *list_argv[] = { "wl-paste", "--list-types", NULL };
    if (run_cmd_capture(list_argv, &mime_raw, &mime_len, CLIP_MIME_MAX_BYTES,
                        CLIP_CMD_TIMEOUT_MS, &trunc) != 0) {
        return;
    }

    int has_utf8 = 0, has_plain = 0, has_png = 0, has_bmp = 0;

    /* Scan newline-separated MIME types. */
    size_t pos = 0;
    while (pos < mime_len) {
        size_t end = pos;
        while (end < mime_len && mime_raw[end] != '\n')
            end++;
        size_t s = pos, e = end;
        while (s < e && isspace((unsigned char)mime_raw[s])) s++;
        while (e > s && isspace((unsigned char)mime_raw[e - 1])) e--;
        size_t l = e - s;
        if (l > 0 && l < 128) {
            char line[128];
            memcpy(line, mime_raw + s, l);
            line[l] = '\0';
            if (strcasecmp(line, "text/plain;charset=utf-8") == 0 ||
                strcasecmp(line, "text/plain; charset=utf-8") == 0) {
                has_utf8 = 1;
            } else if (strcasecmp(line, "text/plain") == 0 ||
                       strncasecmp(line, "text/plain;", 11) == 0 ||
                       strcmp(line, "UTF8_STRING") == 0) {
                has_plain = 1;
            } else if (strcasecmp(line, "image/png") == 0) {
                has_png = 1;
            } else if (strcasecmp(line, "image/bmp") == 0) {
                has_bmp = 1;
            }
        }
        pos = (end < mime_len) ? end + 1 : mime_len;
    }
    free(mime_raw);

    uint8_t *data = NULL;
    size_t len = 0;

    if (has_utf8 || has_plain) {
        int ok = -1;
        if (has_utf8) {
            char *argv[] = { "wl-paste", "--no-newline", "--type", "text/plain;charset=utf-8", NULL };
            ok = run_cmd_capture(argv, &data, &len, PLH_CLIP_MAX_DATA, CLIP_CMD_TIMEOUT_MS, &trunc);
        }
        if (ok != 0 && !trunc) {
            char *argv[] = { "wl-paste", "--no-newline", NULL };
            ok = run_cmd_capture(argv, &data, &len, PLH_CLIP_MAX_DATA, CLIP_CMD_TIMEOUT_MS, &trunc);
        }
        if (ok == 0 && len > 0 && len <= PLH_CLIP_MAX_DATA) {
            worker_post_result(PLH_CLIP_FMT_TEXT, data, (uint32_t)len);
            return;
        }
        free(data);
        return;
    }

    if (!clip_images_enabled())
        return;

    if (has_png) {
        char *argv[] = { "wl-paste", "--type", "image/png", NULL };
        if (run_cmd_capture(argv, &data, &len, PLH_CLIP_MAX_DATA, CLIP_CMD_TIMEOUT_MS, &trunc) == 0 &&
            len >= 8u && len <= PLH_CLIP_MAX_DATA) {
            worker_post_result(PLH_CLIP_FMT_PNG, data, (uint32_t)len);
            return;
        }
        free(data);
        return;
    }

    if (has_bmp) {
        char *argv[] = { "wl-paste", "--type", "image/bmp", NULL };
        if (run_cmd_capture(argv, &data, &len, PLH_CLIP_MAX_DATA + CLIP_BMP_HDR_SIZE,
                            CLIP_CMD_TIMEOUT_MS, &trunc) == 0 &&
            len > CLIP_BMP_HDR_SIZE && data[0] == 'B' && data[1] == 'M') {
            size_t dib_len = len - CLIP_BMP_HDR_SIZE;
            if (dib_len >= 12u && dib_len <= PLH_CLIP_MAX_DATA) {
                memmove(data, data + CLIP_BMP_HDR_SIZE, dib_len);
                worker_post_result(PLH_CLIP_FMT_DIB, data, (uint32_t)dib_len);
                return;
            }
        }
        free(data);
    }
}

static void *worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        pid_t to_reap[CLIP_MAX_REAP];
        int nreap = 0;
        int do_write = 0;
        uint32_t wfmt = 0, wlen = 0;
        uint8_t *wbuf = NULL;
        int do_read = 0;

        pthread_mutex_lock(&worker_mu);
        while (!worker_stop && !has_write && !want_read && nreap_pids == 0)
            pthread_cond_wait(&worker_cv, &worker_mu);

        if (nreap_pids > 0) {
            nreap = nreap_pids;
            memcpy(to_reap, reap_pids, (size_t)nreap * sizeof(pid_t));
            nreap_pids = 0;
        }

        if (worker_stop) {
            pthread_mutex_unlock(&worker_mu);
            for (int i = 0; i < nreap; i++)
                reap_pid_bounded(to_reap[i], 100);
            break;
        }

        if (has_write) {
            do_write = 1;
            wfmt = write_fmt;
            wbuf = write_buf;
            wlen = write_len;
            write_buf = NULL;
            write_len = 0;
            has_write = 0;
        } else if (want_read) {
            do_read = 1;
            want_read = 0;
        }
        pthread_mutex_unlock(&worker_mu);

        for (int i = 0; i < nreap; i++)
            reap_pid_bounded(to_reap[i], 100);

        if (do_write) {
            worker_do_write(wfmt, wbuf, wlen);
            free(wbuf);
        } else if (do_read) {
            worker_do_read();
        }
    }
    return NULL;
}

static int ensure_worker(void)
{
    if (worker_started)
        return 0;
    pthread_mutex_lock(&worker_mu);
    worker_stop = 0;
    pthread_mutex_unlock(&worker_mu);
    if (pthread_create(&worker_tid, NULL, worker_main, NULL) != 0) {
        PLH_ERR(MOD, "pthread_create failed: %m");
        return -1;
    }
    worker_started = 1;
    return 0;
}

static void queue_reap(pid_t pid)
{
    if (pid <= 0)
        return;
    int st = 0;
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD))
        return;

    if (ensure_worker() == 0) {
        pthread_mutex_lock(&worker_mu);
        if (nreap_pids < CLIP_MAX_REAP)
            reap_pids[nreap_pids++] = pid;
        pthread_cond_signal(&worker_cv);
        pthread_mutex_unlock(&worker_mu);
    } else {
        reap_pid_bounded(pid, 50);
    }
}

/* ------------------------------------------------------------------ subscribers & broadcast */
static int is_subscribed(const struct plh_client *c)
{
    for (int i = 0; i < nsubs; i++)
        if (subs[i] == c)
            return 1;
    return 0;
}

static void broadcast_clip(struct plh_client *skip, uint32_t fmt, const void *data, uint32_t len)
{
    if (nsubs == 0)
        return;
    struct plh_clip_hdr hdr = {
        .format = fmt,
        .size   = len,
        .seq    = ++clip_seq,
        .flags  = 0,
    };
    struct plh_client *snap[CLIP_MAX_SUBS];
    int n = nsubs;
    memcpy(snap, subs, (size_t)n * sizeof snap[0]);
    for (int i = 0; i < n; i++) {
        if (snap[i] == skip)
            continue;
        if (!is_subscribed(snap[i]))
            continue;
        plh_send2(snap[i], PLH_MSG_CLIP_EVENT, PLH_F_EVENT, 0, &hdr, sizeof hdr, data, len);
    }
}

/* ------------------------------------------------------------------ Wayland watcher */
static void stop_watcher(void)
{
    if (watch_fd >= 0) {
        plh_loop_del_fd(watch_fd);
        close(watch_fd);
        watch_fd = -1;
    }
    if (watch_pid > 0) {
        pid_t pid = watch_pid;
        watch_pid = -1;
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);
        queue_reap(pid);
    }
}

static void on_watch_pipe(int fd, uint32_t events, void *data)
{
    (void)data;
    char tmp[256];
    int got_event = 0;
    int eof = 0;

    for (;;) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n > 0) {
            got_event = 1;
        } else if (n == 0) {
            eof = 1;
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (errno == EINTR)
                continue;
            eof = 1;
            break;
        }
    }

    if (got_event && nsubs > 0 && ensure_worker() == 0) {
        pthread_mutex_lock(&worker_mu);
        want_read = 1;
        pthread_cond_signal(&worker_cv);
        pthread_mutex_unlock(&worker_mu);
    }

    if (eof || (events & (EPOLLHUP | EPOLLERR))) {
        PLH_WARN(MOD, "wl-paste --watch exited; Linux->Wine clipboard watch stopped");
        stop_watcher();
    }
}

static void start_watcher(void)
{
    if (watch_fd >= 0 || !linux_clip_enabled())
        return;
    if (ensure_worker() < 0)
        return;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) {
        PLH_WARN(MOD, "pipe2 failed: %m");
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        PLH_WARN(MOD, "fork failed: %m");
        close(pfd[0]);
        close(pfd[1]);
        return;
    }
    if (pid == 0) {
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2)
                close(devnull);
        }
        dup2(pfd[1], STDOUT_FILENO);
        reset_child_signals();
        char *argv[] = { "wl-paste", "--watch", "sh", "-c", "printf '\\n'", NULL };
        execvp(argv[0], argv);
        _exit(127);
    }

    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0)
        fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    if (plh_loop_add_fd(pfd[0], EPOLLIN, on_watch_pipe, NULL) < 0) {
        PLH_WARN(MOD, "plh_loop_add_fd(watch_fd) failed: %m");
        close(pfd[0]);
        kill(-pid, SIGTERM);
        kill(pid, SIGTERM);
        queue_reap(pid);
        return;
    }

    watch_fd = pfd[0];
    watch_pid = pid;
    PLH_INFO(MOD, "started wl-paste --watch (pid %ld)", (long)pid);
}

/* ------------------------------------------------------------------ worker result callback */
static void on_worker_result(int fd, uint32_t events, void *data)
{
    (void)events;
    (void)data;
    uint64_t val = 0;
    while (read(fd, &val, sizeof val) > 0)
        ;

    uint32_t fmt = 0, len = 0;
    uint8_t *buf = NULL;
    int got = 0;

    pthread_mutex_lock(&worker_mu);
    if (has_result) {
        got = 1;
        fmt = result_fmt;
        buf = result_buf;
        len = result_len;
        result_buf = NULL;
        result_len = 0;
        has_result = 0;
    }
    pthread_mutex_unlock(&worker_mu);

    if (!got)
        return;

    struct clip_fp fp = make_fp(fmt, buf, len);
    if (fp_equal(&fp, &last_fp)) {
        free(buf);
        return;
    }
    /* Guard against compositor/Klipper converting our own image/bmp write into image/png. */
    if (last_set_format == PLH_CLIP_FMT_DIB && fmt == PLH_CLIP_FMT_PNG &&
        (plh_now_ns() - last_set_ns) < CLIP_DIB_ECHO_NS) {
        free(buf);
        return;
    }

    last_fp = fp;
    PLH_DBG(MOD, "Linux->Wine clipboard event: fmt=%u size=%u", fmt, len);
    broadcast_clip(NULL, fmt, buf, len);
    free(buf);
}

/* ------------------------------------------------------------------ service callbacks */
static int clip_init(void)
{
    result_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (result_efd < 0) {
        PLH_ERR(MOD, "eventfd failed: %m");
        return -1;
    }
    if (plh_loop_add_fd(result_efd, EPOLLIN, on_worker_result, NULL) < 0) {
        PLH_ERR(MOD, "plh_loop_add_fd(result_efd) failed: %m");
        close(result_efd);
        result_efd = -1;
        return -1;
    }
    PLH_INFO(MOD, "initialized (wayland=%s)", linux_clip_enabled() ? "yes" : "no");
    return 0;
}

static void clip_fini(void)
{
    stop_watcher();

    if (worker_started) {
        pthread_mutex_lock(&worker_mu);
        worker_stop = 1;
        pthread_cond_broadcast(&worker_cv);
        pthread_mutex_unlock(&worker_mu);
        pthread_join(worker_tid, NULL);
        worker_started = 0;
    }

    if (result_efd >= 0) {
        plh_loop_del_fd(result_efd);
        close(result_efd);
        result_efd = -1;
    }

    pthread_mutex_lock(&worker_mu);
    free(write_buf);
    write_buf = NULL;
    write_len = 0;
    has_write = 0;

    free(result_buf);
    result_buf = NULL;
    result_len = 0;
    has_result = 0;

    want_read = 0;
    int nreap = nreap_pids;
    pid_t leftover[CLIP_MAX_REAP];
    memcpy(leftover, reap_pids, (size_t)nreap * sizeof(pid_t));
    nreap_pids = 0;
    pthread_mutex_unlock(&worker_mu);

    for (int i = 0; i < nreap; i++)
        reap_pid_bounded(leftover[i], 100);

    nsubs = 0;
    memset(&last_fp, 0, sizeof last_fp);
}

static void clip_client_gone(struct plh_client *c)
{
    int found = 0;
    for (int i = 0; i < nsubs; i++) {
        if (subs[i] == c) {
            memmove(&subs[i], &subs[i + 1], (size_t)(nsubs - i - 1) * sizeof subs[0]);
            nsubs--;
            found = 1;
            break;
        }
    }
    if (found) {
        PLH_INFO(MOD, "client %u unsubscribed (subscribers=%d)", plh_client_id(c), nsubs);
        if (nsubs == 0)
            stop_watcher();
    }
}

static void handle_subscribe(struct plh_client *c, const struct plh_msg_hdr *h)
{
    if (!is_subscribed(c)) {
        if (nsubs >= CLIP_MAX_SUBS) {
            if (h->seq != 0)
                plh_reply_error(c, h, PLH_E_BUSY, "too many clipboard subscribers");
            return;
        }
        subs[nsubs++] = c;
        PLH_INFO(MOD, "client %u subscribed (subscribers=%d)", plh_client_id(c), nsubs);
        if (nsubs == 1)
            start_watcher();
    }
    if (h->seq != 0)
        plh_reply(c, h, NULL, 0);
}

static void handle_set(struct plh_client *c, const struct plh_msg_hdr *h, const void *payload)
{
    if (h->size < sizeof(struct plh_clip_hdr)) {
        if (h->seq != 0)
            plh_reply_error(c, h, PLH_E_INVAL, "clipboard header too short");
        return;
    }

    struct plh_clip_hdr ch;
    memcpy(&ch, payload, sizeof ch);

    if (ch.size > PLH_CLIP_MAX_DATA || sizeof ch + ch.size > h->size) {
        if (h->seq != 0)
            plh_reply_error(c, h, PLH_E_INVAL, "invalid clipboard payload size");
        return;
    }

    switch (ch.format) {
    case PLH_CLIP_FMT_TEXT:
        break;
    case PLH_CLIP_FMT_PNG:
        if (!clip_images_enabled()) {
            if (h->seq != 0) plh_reply(c, h, NULL, 0);
            return;
        }
        if (ch.size < 8u) {
            if (h->seq != 0)
                plh_reply_error(c, h, PLH_E_INVAL, "PNG payload too short");
            return;
        }
        break;
    case PLH_CLIP_FMT_DIB:
        if (!clip_images_enabled()) {
            if (h->seq != 0) plh_reply(c, h, NULL, 0);
            return;
        }
        if (ch.size < 12u) {
            if (h->seq != 0)
                plh_reply_error(c, h, PLH_E_INVAL, "DIB payload too short");
            return;
        }
        break;
    default:
        if (h->seq != 0)
            plh_reply_error(c, h, PLH_E_INVAL, "unsupported clipboard format %u", ch.format);
        return;
    }

    const uint8_t *data = (const uint8_t *)payload + sizeof ch;
    struct clip_fp fp = make_fp(ch.format, data, ch.size);

    if (fp_equal(&fp, &last_fp)) {
        if (h->seq != 0)
            plh_reply(c, h, NULL, 0);
        return;
    }

    last_fp = fp;
    last_set_ns = plh_now_ns();
    last_set_format = ch.format;

    PLH_DBG(MOD, "Wine->Linux clipboard set from client %u: fmt=%u size=%u",
            plh_client_id(c), ch.format, ch.size);

    if (linux_clip_enabled() && ensure_worker() == 0) {
        uint8_t *copy = NULL;
        if (ch.size > 0) {
            copy = malloc(ch.size);
            if (!copy) {
                if (h->seq != 0)
                    plh_reply_error(c, h, PLH_E_NOMEM, "out of memory");
                return;
            }
            memcpy(copy, data, ch.size);
        }
        pthread_mutex_lock(&worker_mu);
        free(write_buf);
        write_buf = copy;
        write_len = ch.size;
        write_fmt = ch.format;
        has_write = 1;
        pthread_cond_signal(&worker_cv);
        pthread_mutex_unlock(&worker_mu);
    }

    /* Relay to any other subscribed clients (also enables headless bridge tests). */
    broadcast_clip(c, ch.format, data, ch.size);

    if (h->seq != 0)
        plh_reply(c, h, NULL, 0);
}

static void clip_handle(struct plh_client *c, const struct plh_msg_hdr *h, const void *payload)
{
    switch (h->type) {
    case PLH_MSG_CLIP_SUBSCRIBE:
        handle_subscribe(c, h);
        break;
    case PLH_MSG_CLIP_SET:
        handle_set(c, h, payload);
        break;
    default:
        if (h->seq != 0)
            plh_reply_error(c, h, PLH_E_UNKNOWN, "unknown clipboard message 0x%04x", h->type);
        break;
    }
}

static const struct plh_service clip_service = {
    .name        = "clipboard",
    .id          = PLH_SVC_CLIPBOARD,
    .init        = clip_init,
    .fini        = clip_fini,
    .handle      = clip_handle,
    .client_gone = clip_client_gone,
};
PLH_SERVICE_REGISTER(clip_service)
