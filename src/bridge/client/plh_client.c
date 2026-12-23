/* plh_client.c — see plh_client.h. Owner: capture. */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "plh_client.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#if defined(__has_include)
#if __has_include(<afunix.h>)
#include <afunix.h>
#define PLH_HAS_AFUNIX_H 1
#endif
#endif
#include <windows.h>
#ifndef PLH_HAS_AFUNIX_H
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
struct sockaddr_un {
    ADDRESS_FAMILY sun_family;
    char sun_path[108];
};
#endif
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
typedef SRWLOCK lock_t;
typedef CONDITION_VARIABLE cond_t;
#define lock_init(l) InitializeSRWLock(l)
#define lock(l) AcquireSRWLockExclusive(l)
#define unlock(l) ReleaseSRWLockExclusive(l)
#define cond_init(c) InitializeConditionVariable(c)
#define cond_broadcast(c) WakeAllConditionVariable(c)
static int cond_wait_ms(cond_t *c, lock_t *l, int ms)
{
    return SleepConditionVariableSRW(c, l, ms < 0 ? INFINITE : (DWORD)ms, 0) ? 0 : -1;
}
#define sock_close closesocket
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
typedef pthread_mutex_t lock_t;
typedef pthread_cond_t cond_t;
#define lock_init(l) pthread_mutex_init(l, NULL)
#define lock(l) pthread_mutex_lock(l)
#define unlock(l) pthread_mutex_unlock(l)
static void cond_init(cond_t *c)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}
#define cond_broadcast(c) pthread_cond_broadcast(c)
static int cond_wait_ms(cond_t *c, lock_t *l, int ms)
{
    if (ms < 0) return pthread_cond_wait(c, l);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(c, l, &ts);
}
#define sock_close close
#endif

#define MAX_PENDING 16

struct pending {
    uint32_t seq;
    int      done;
    int      status;
    void    *buf;
    uint32_t cap;
    uint32_t len;
};

struct plh_conn {
    sock_t       s;
    int          tcp;
    lock_t       send_lock;
    lock_t       state_lock;   /* pending[], reading, dead, cb, cb_user */
    cond_t       cond;
    uint32_t     next_seq;
    struct pending *pending[MAX_PENDING];
    int          reading;      /* a thread is currently reading */
    int          dead;
    int          reader_thread;
    plh_event_cb cb;
    void        *cb_user;
    uint8_t     *rbuf;
    uint32_t     rcap;
#ifdef _WIN32
    HANDLE       thread;
    DWORD        thread_id;
    int          wsa_started;
#else
    pthread_t    thread;
#endif
};

uint64_t plh_client_now_ns(void)
{
#ifdef _WIN32
    static volatile LONG64 freq;
    LONG64 f = InterlockedCompareExchange64(&freq, 0, 0);
    if (!f) {
        LARGE_INTEGER li;
        if (!QueryPerformanceFrequency(&li) || li.QuadPart <= 0) return 0;
        InterlockedExchange64(&freq, li.QuadPart);
        f = li.QuadPart;
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    uint64_t ticks = (uint64_t)t.QuadPart;
    uint64_t uf = (uint64_t)f;
    uint64_t sec = ticks / uf;
    uint64_t rem = ticks % uf;
#ifdef __SIZEOF_INT128__
    return sec * 1000000000ull + (uint64_t)(((__uint128_t)rem * 1000000000ull) / uf);
#else
    return sec * 1000000000ull + (rem * 1000000000ull) / uf;
#endif
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* ------------------------------------------------------------------ paths */
static int bridge_dir(char *out, size_t cap)
{
    const char *d = getenv("PLH_BRIDGE_DIR");
    if (d && *d) {
        int n = snprintf(out, cap, "%s", d);
        return (n < 0 || (size_t)n >= cap) ? -1 : 0;
    }
    const char *x = getenv("XDG_RUNTIME_DIR");
    /* Wine renames XDG_* to WINE_HOST_XDG_* in the Windows environment (observed, Wine 11.20) */
    if (!x || !*x) x = getenv("WINE_HOST_XDG_RUNTIME_DIR");
    if (!x || !*x) return -1;
    int n = snprintf(out, cap, "%s/%s", x, PLH_RUNTIME_SUBDIR);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

#ifdef _WIN32
/* "/run/user/1000/x" -> "Z:\run\user\1000\x" */
static int unix_to_dos(const char *u, char *out, size_t cap)
{
    int n = snprintf(out, cap, "Z:%s", u);
    if (n < 0 || (size_t)n >= cap) return -1;
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
    return 0;
}
#endif

static int read_small_file(const char *unix_path, void *buf, size_t cap, size_t *len)
{
#ifdef _WIN32
    char dos[600];
    if (unix_to_dos(unix_path, dos, sizeof dos) < 0) return -1;
    HANDLE h = CreateFileA(dos, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    size_t total = 0;
    while (total < cap) {
        DWORD n = 0;
        if (!ReadFile(h, (uint8_t *)buf + total, (DWORD)(cap - total), &n, NULL)) {
            CloseHandle(h);
            return -1;
        }
        if (n == 0) break;
        total += n;
    }
    CloseHandle(h);
    *len = total;
#else
    int fd = open(unix_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    size_t total = 0;
    while (total < cap) {
        ssize_t n = read(fd, (uint8_t *)buf + total, cap - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(fd);
    *len = total;
#endif
    return 0;
}

/* ------------------------------------------------------------------ raw socket */
static int send_all(sock_t s, const void *p, size_t n)
{
    const char *b = p;
    while (n) {
#ifdef _WIN32
        int r = send(s, b, (int)n, 0);
        if (r <= 0) return -1;
#else
        ssize_t r = send(s, b, n, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
#endif
        b += r; n -= (size_t)r;
    }
    return 0;
}

static int recv_all(sock_t s, void *p, size_t n)
{
    char *b = p;
    while (n) {
#ifdef _WIN32
        int r = recv(s, b, (int)n, 0);
        if (r <= 0) return -1;
#else
        ssize_t r = recv(s, b, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
#endif
        b += r; n -= (size_t)r;
    }
    return 0;
}

/* waits for readable data; 1 = ready, 0 = timeout, <0 error */
static int wait_readable(sock_t s, int ms)
{
#ifdef _WIN32
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(s, &rs);
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    int r = select(0, &rs, NULL, NULL, ms < 0 ? NULL : &tv);
    return r < 0 ? -1 : r;
#else
    struct pollfd pfd = { s, POLLIN, 0 };
    int r;
    do r = poll(&pfd, 1, ms); while (r < 0 && errno == EINTR);
    return r < 0 ? -1 : r;
#endif
}

static int send_msg(struct plh_conn *c, uint16_t type, uint32_t seq, const void *p, uint32_t len)
{
    if (len > PLH_MAX_PAYLOAD || (len > 0 && !p)) return PLH_E_INVAL;
    struct plh_msg_hdr h = { PLH_PROTO_MAGIC, type, 0, len, seq };
    lock(&c->send_lock);
    int r = send_all(c->s, &h, sizeof h);
    if (!r && len) r = send_all(c->s, p, len);
    unlock(&c->send_lock);
    if (r) {
        lock(&c->state_lock);
        c->dead = 1;
        cond_broadcast(&c->cond);
        unlock(&c->state_lock);
        return PLH_E_IO;
    }
    return PLH_OK;
}

/* reads a full message into c->rbuf (called by a single reader at a time) */
static int read_msg(struct plh_conn *c, struct plh_msg_hdr *h)
{
    if (recv_all(c->s, h, sizeof *h) < 0) return PLH_E_IO;
    if (h->magic != PLH_PROTO_MAGIC || h->size > PLH_MAX_PAYLOAD) return PLH_E_PROTO;
    if (h->size + 8 > c->rcap) {
        uint8_t *nb = realloc(c->rbuf, h->size + 8);
        if (!nb) return PLH_E_NOMEM;
        c->rbuf = nb; c->rcap = h->size + 8;
    }
    if (h->size && recv_all(c->s, c->rbuf, h->size) < 0) return PLH_E_IO;
    /* SCM_RIGHTS fds (native) are not collected by this library */
    return PLH_OK;
}

/* dispatches a message that was read; called WITHOUT state_lock */
static void deliver(struct plh_conn *c, const struct plh_msg_hdr *h)
{
    lock(&c->state_lock);
    if ((h->flags & PLH_F_REPLY) && h->seq) {
        for (int i = 0; i < MAX_PENDING; i++) {
            struct pending *p = c->pending[i];
            if (p && p->seq == h->seq && !p->done) {
                p->len = h->size;
                if (h->type == PLH_MSG_ERROR) {
                    struct plh_error e = { .status = PLH_E_PROTO };
                    memcpy(&e, c->rbuf, h->size < sizeof e ? h->size : sizeof e);
                    p->status = e.status ? e.status : PLH_E_PROTO;
                } else {
                    p->status = PLH_OK;
                }
                if (p->buf) memcpy(p->buf, c->rbuf, h->size < p->cap ? h->size : p->cap);
                p->done = 1;
                cond_broadcast(&c->cond);
                unlock(&c->state_lock);
                return;
            }
        }
    }
    plh_event_cb cb = c->cb;
    void *cb_user = c->cb_user;
    unlock(&c->state_lock);
    if (cb) cb(cb_user, h, c->rbuf);
}

/* ------------------------------------------------------------------ reader */
#ifdef _WIN32
static DWORD WINAPI reader_main(void *arg)
#else
static void *reader_main(void *arg)
#endif
{
    struct plh_conn *c = arg;
    for (;;) {
        struct plh_msg_hdr h;
        if (read_msg(c, &h) != PLH_OK) break;
        deliver(c, &h);
    }
    lock(&c->state_lock);
    c->dead = 1;
    plh_event_cb cb = c->cb;
    void *cb_user = c->cb_user;
    cond_broadcast(&c->cond);
    unlock(&c->state_lock);
    if (cb) {
        struct plh_msg_hdr h = { PLH_PROTO_MAGIC, PLH_MSG_BYE, PLH_F_EVENT, 0, 0 };
        cb(cb_user, &h, NULL); /* signals the disconnection */
    }
    return 0;
}

int plh_conn_start_reader(struct plh_conn *c)
{
    lock(&c->state_lock);
    if (c->dead) { unlock(&c->state_lock); return PLH_E_IO; }
    if (c->reader_thread || c->reading) { unlock(&c->state_lock); return PLH_E_BUSY; }
    c->reader_thread = 1;
    unlock(&c->state_lock);
#ifdef _WIN32
    DWORD tid = 0;
    HANDLE th = CreateThread(NULL, 0, reader_main, c, 0, &tid);
    lock(&c->state_lock);
    if (!th) {
        c->reader_thread = 0;
        cond_broadcast(&c->cond);
        unlock(&c->state_lock);
        return PLH_E_NOMEM;
    }
    c->thread = th;
    c->thread_id = tid;
    unlock(&c->state_lock);
#else
    pthread_t th;
    if (pthread_create(&th, NULL, reader_main, c) != 0) {
        lock(&c->state_lock);
        c->reader_thread = 0;
        cond_broadcast(&c->cond);
        unlock(&c->state_lock);
        return PLH_E_NOMEM;
    }
    lock(&c->state_lock);
    c->thread = th;
    unlock(&c->state_lock);
#endif
    return PLH_OK;
}

/* ------------------------------------------------------------------ API */
int plh_conn_is_tcp(const struct plh_conn *c) { return c->tcp; }

void plh_conn_set_event_cb(struct plh_conn *c, plh_event_cb cb, void *user)
{
    lock(&c->state_lock);
    c->cb = cb;
    c->cb_user = user;
    unlock(&c->state_lock);
}

int plh_conn_send(struct plh_conn *c, uint16_t type, const void *payload, uint32_t len)
{
    return send_msg(c, type, 0, payload, len);
}

int plh_conn_request(struct plh_conn *c, uint16_t type, const void *req, uint32_t req_len,
                     void *reply, uint32_t reply_cap, uint32_t *reply_len, int timeout_ms)
{
    struct pending p = { 0 };
    p.buf = reply; p.cap = reply_cap;
    int slot = -1;
    lock(&c->state_lock);
    if (c->dead) { unlock(&c->state_lock); return PLH_E_IO; }
    for (int i = 0; i < MAX_PENDING; i++) if (!c->pending[i]) { slot = i; break; }
    if (slot < 0) { unlock(&c->state_lock); return PLH_E_BUSY; }
    if (++c->next_seq == 0) c->next_seq = 1;
    p.seq = c->next_seq;
    c->pending[slot] = &p;
    unlock(&c->state_lock);

    int r = send_msg(c, type, p.seq, req, req_len);
    uint64_t deadline = timeout_ms < 0 ? 0 : plh_client_now_ns() + (uint64_t)timeout_ms * 1000000ull;

    lock(&c->state_lock);
    while (!r && !p.done && !c->dead) {
        int left = -1;
        if (timeout_ms >= 0) {
            uint64_t now = plh_client_now_ns();
            if (now >= deadline) { r = PLH_E_AGAIN; break; }
            uint64_t rem_ms = (deadline - now) / 1000000ull + 1;
            left = rem_ms > (uint64_t)INT_MAX ? INT_MAX : (int)rem_ms;
        }
        if (c->reader_thread || c->reading) {
            cond_wait_ms(&c->cond, &c->state_lock, left);
            continue;
        }
        /* no reader: read ourselves */
        c->reading = 1;
        unlock(&c->state_lock);
        int w = wait_readable(c->s, left);
        struct plh_msg_hdr h;
        int rr = PLH_OK;
        if (w > 0) {
            rr = read_msg(c, &h);
            if (rr == PLH_OK) deliver(c, &h);
        } else if (w < 0) {
            rr = PLH_E_IO;
        }
        lock(&c->state_lock);
        c->reading = 0;
        if (rr != PLH_OK) c->dead = 1;
        cond_broadcast(&c->cond);
    }
    if (!r && !p.done) r = PLH_E_IO;
    if (!r) r = p.status;
    c->pending[slot] = NULL;
    unlock(&c->state_lock);
    if (reply_len) *reply_len = p.len;
    return r;
}

int plh_conn_poll(struct plh_conn *c, int timeout_ms)
{
    lock(&c->state_lock);
    if (c->reader_thread || c->reading || c->dead) {
        int dead = c->dead;
        unlock(&c->state_lock);
        return dead ? PLH_E_IO : PLH_E_BUSY;
    }
    c->reading = 1;
    unlock(&c->state_lock);
    int count = 0, rr = PLH_OK;
    uint64_t deadline = timeout_ms < 0 ? 0 : plh_client_now_ns() + (uint64_t)timeout_ms * 1000000ull;
    for (;;) {
        int left = -1;
        if (timeout_ms >= 0) {
            uint64_t now = plh_client_now_ns();
            if (count > 0 && now >= deadline) break;
            if (now >= deadline) {
                left = 0;
            } else {
                uint64_t rem_ms = (deadline - now) / 1000000ull;
                left = rem_ms > (uint64_t)INT_MAX ? INT_MAX : (int)rem_ms;
            }
        }
        int w = wait_readable(c->s, count ? 0 : left);
        if (w <= 0) { if (w < 0) rr = PLH_E_IO; break; }
        struct plh_msg_hdr h;
        rr = read_msg(c, &h);
        if (rr != PLH_OK) break;
        deliver(c, &h);
        count++;
    }
    lock(&c->state_lock);
    c->reading = 0;
    if (rr != PLH_OK) c->dead = 1;
    cond_broadcast(&c->cond);
    unlock(&c->state_lock);
    return rr != PLH_OK ? rr : count;
}

void plh_conn_log(struct plh_conn *c, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    send_msg(c, PLH_MSG_LOG, 0, buf, (uint32_t)n);
}

static void wipe_mem(void *p, size_t n)
{
#ifdef _WIN32
    SecureZeroMemory(p, n);
#else
    explicit_bzero(p, n);
#endif
}

int plh_conn_open(struct plh_conn **out, uint32_t client_kind, const char *name, struct plh_hello_reply *reply_out)
{
    char dir[400], path[512];
    struct plh_hello hello = { .version_major = PLH_PROTO_VERSION_MAJOR, .version_minor = PLH_PROTO_VERSION_MINOR,
                               .client_kind = client_kind };
    *out = NULL;
    if (bridge_dir(dir, sizeof dir) < 0) return PLH_E_NOENT;
    snprintf(hello.name, sizeof hello.name, "%s", name ? name : "?");

    struct plh_conn *c = calloc(1, sizeof *c);
    if (!c) return PLH_E_NOMEM;
    c->s = BAD_SOCK;
    lock_init(&c->send_lock);
    lock_init(&c->state_lock);
    cond_init(&c->cond);

    int r = PLH_E_IO;
#ifdef _WIN32
    hello.pid = GetCurrentProcessId();
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) goto fail;
    c->wsa_started = 1;
    const char *ft = getenv("PLH_BRIDGE_FORCE_TCP");
    const char *pu = getenv("PLH_BRIDGE_PREFER_UNIX");
    int force_tcp = ft && strcmp(ft, "1") == 0;
    int prefer_unix = !force_tcp && pu && strcmp(pu, "1") == 0;
    int use_tcp = 1;
    if (prefer_unix) {
        char unix_sock[512], dos_sock[600];
        struct sockaddr_un a;
        int pl = snprintf(unix_sock, sizeof unix_sock, "%s/%s", dir, PLH_SOCKET_NAME);
        if (pl > 0 && (size_t)pl < sizeof unix_sock &&
            unix_to_dos(unix_sock, dos_sock, sizeof dos_sock) == 0 &&
            strlen(dos_sock) < sizeof a.sun_path) {
            sock_t us = socket(AF_UNIX, SOCK_STREAM, 0);
            if (us != BAD_SOCK) {
                memset(&a, 0, sizeof a);
                a.sun_family = AF_UNIX;
                memcpy(a.sun_path, dos_sock, strlen(dos_sock) + 1);
                if (connect(us, (struct sockaddr *)&a, sizeof a) == 0) {
                    c->s = us;
                    c->tcp = 0;
                    use_tcp = 0;
                    /* Best-effort token load; harmless over AF_UNIX (SO_PEERCRED authenticates) */
                    size_t tlen = 0;
                    int tpl = snprintf(path, sizeof path, "%s/%s", dir, PLH_TOKEN_FILE);
                    if (tpl > 0 && (size_t)tpl < sizeof path) {
                        if (read_small_file(path, hello.token, sizeof hello.token, &tlen) < 0 ||
                            tlen != PLH_TOKEN_SIZE) {
                            memset(hello.token, 0, sizeof hello.token);
                        }
                    }
                } else {
                    sock_close(us);
                }
            }
        }
    }
#else
    hello.pid = (uint32_t)getpid();
    const char *ft = getenv("PLH_BRIDGE_FORCE_TCP");
    int use_tcp = ft && *ft == '1';
#endif
    if (use_tcp) {
        char portbuf[16] = { 0 };
        size_t len = 0;
        int pl = snprintf(path, sizeof path, "%s/%s", dir, PLH_PORT_FILE);
        if (pl < 0 || (size_t)pl >= sizeof path) { r = PLH_E_INVAL; goto fail; }
        if (read_small_file(path, portbuf, sizeof portbuf - 1, &len) < 0) { r = PLH_E_NOENT; goto fail; }
        char *end = NULL;
        long port = strtol(portbuf, &end, 10);
        if (!end || end == portbuf || (*end != '\0' && *end != '\n' && *end != '\r') || port < 1 || port > 65535) {
            r = PLH_E_PROTO;
            goto fail;
        }
        pl = snprintf(path, sizeof path, "%s/%s", dir, PLH_TOKEN_FILE);
        if (pl < 0 || (size_t)pl >= sizeof path) { r = PLH_E_INVAL; goto fail; }
        if (read_small_file(path, hello.token, sizeof hello.token, &len) < 0 || len != PLH_TOKEN_SIZE) {
            r = PLH_E_AUTH;
            goto fail;
        }
#ifdef _WIN32
        c->s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
        c->s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#endif
        if (c->s == BAD_SOCK) goto fail;
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(c->s, (struct sockaddr *)&a, sizeof a) != 0) { r = PLH_E_NOENT; goto fail; }
        int one = 1;
        setsockopt(c->s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
        c->tcp = 1;
    } else {
#ifndef _WIN32
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        int pl = snprintf(path, sizeof path, "%s/%s", dir, PLH_SOCKET_NAME);
        if (pl < 0 || (size_t)pl >= sizeof path || (size_t)pl >= sizeof a.sun_path) goto fail;
        strcpy(a.sun_path, path);
        c->s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (c->s == BAD_SOCK) goto fail;
        if (connect(c->s, (struct sockaddr *)&a, sizeof a) != 0) { r = PLH_E_NOENT; goto fail; }
#endif
    }

    struct plh_hello_reply rep;
    memset(&rep, 0, sizeof rep);
    uint32_t rl = 0;
    r = plh_conn_request(c, PLH_MSG_HELLO, &hello, sizeof hello, &rep, sizeof rep, &rl, 5000);
    wipe_mem(hello.token, sizeof hello.token);
    if (r == PLH_OK) {
        if (rl < sizeof(rep.status)) r = PLH_E_PROTO;
        else r = rep.status;
    }
    if (r != PLH_OK) goto fail;
    if (reply_out) *reply_out = rep;
    c->dead = 0;
    *out = c;
    return PLH_OK;
fail:
    wipe_mem(hello.token, sizeof hello.token);
    if (c->s != BAD_SOCK) sock_close(c->s);
#ifdef _WIN32
    if (c->wsa_started) WSACleanup();
#else
    pthread_cond_destroy(&c->cond);
    pthread_mutex_destroy(&c->state_lock);
    pthread_mutex_destroy(&c->send_lock);
#endif
    free(c->rbuf);
    free(c);
    return r;
}

void plh_conn_close(struct plh_conn *c)
{
    if (!c) return;
    send_msg(c, PLH_MSG_BYE, 0, NULL, 0);
    lock(&c->state_lock);
    c->dead = 1;
    int has_reader = c->reader_thread;
    c->reader_thread = 0;
#ifdef _WIN32
    HANDLE th = c->thread;
    DWORD tid = c->thread_id;
    c->thread = NULL;
#else
    pthread_t th = c->thread;
#endif
    cond_broadcast(&c->cond);
    unlock(&c->state_lock);

#ifdef _WIN32
    shutdown(c->s, SD_BOTH);
    sock_close(c->s);
    c->s = BAD_SOCK;
    if (has_reader && th) {
        if (GetCurrentThreadId() != tid) WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
    }
    if (c->wsa_started) WSACleanup();
#else
    shutdown(c->s, SHUT_RDWR);
    if (has_reader && !pthread_equal(pthread_self(), th)) pthread_join(th, NULL);
    sock_close(c->s);
    c->s = BAD_SOCK;
    pthread_cond_destroy(&c->cond);
    pthread_mutex_destroy(&c->state_lock);
    pthread_mutex_destroy(&c->send_lock);
#endif
    free(c->rbuf);
    free(c);
}

/* ------------------------------------------------------------------ shm */
int plh_shm_map(struct plh_shm_map *m, const char *name, uint64_t size)
{
    if (!m) return PLH_E_INVAL;
    memset(m, 0, sizeof *m);
    if (!name || !*name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
        strchr(name, '/') || strchr(name, '\\') || size == 0) {
        return PLH_E_INVAL;
    }
#ifdef _WIN32
    char path[300];
    int pl = snprintf(path, sizeof path, "Z:\\dev\\shm\\%s", name);
    if (pl < 0 || (size_t)pl >= sizeof path) return PLH_E_INVAL;
    HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return PLH_E_NOENT;
    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(f, &fsz) || fsz.QuadPart < 0 || (uint64_t)fsz.QuadPart < size) {
        CloseHandle(f);
        return PLH_E_INVAL;
    }
    HANDLE mp = CreateFileMappingA(f, NULL, PAGE_READWRITE, (DWORD)(size >> 32), (DWORD)size, NULL);
    if (!mp) { CloseHandle(f); return PLH_E_IO; }
    void *p = MapViewOfFile(mp, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)size);
    if (!p) { CloseHandle(mp); CloseHandle(f); return PLH_E_IO; }
    m->priv[0] = f;
    m->priv[1] = mp;
#else
    char path[300];
    int pl = snprintf(path, sizeof path, "/dev/shm/%s", name);
    if (pl < 0 || (size_t)pl >= sizeof path) return PLH_E_INVAL;
    int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return PLH_E_NOENT;
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
        st.st_size < 0 || (uint64_t)st.st_size < size) {
        close(fd);
        return PLH_E_INVAL;
    }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return PLH_E_IO;
#endif
    m->ptr = p;
    m->size = size;
    return PLH_OK;
}

void plh_shm_unmap(struct plh_shm_map *m)
{
    if (!m || !m->ptr) return;
#ifdef _WIN32
    UnmapViewOfFile(m->ptr);
    CloseHandle((HANDLE)m->priv[1]);
    CloseHandle((HANDLE)m->priv[0]);
#else
    munmap(m->ptr, m->size);
#endif
    memset(m, 0, sizeof *m);
}
