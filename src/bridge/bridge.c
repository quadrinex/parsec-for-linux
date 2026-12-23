/*
 * plh-bridge — native daemon of the parsec-for-linux bridge. Owner: capture.
 * Single-threaded epoll loop, listens on AF_UNIX (native clients, fds) and TCP 127.0.0.1 (PE under Wine, token).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "plh_bridge.h"

struct plh_config plh_cfg = { .cap_backend = "auto" };

/* ------------------------------------------------------------------ log / time */
uint64_t plh_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void plh_log(int level, const char *mod, const char *fmt, ...)
{
    static const char *lv[] = { "ERR", "WRN", "INF", "DBG" };
    if (level > PLH_LOG_INFO + plh_cfg.verbose)
        return;
    va_list ap;
    va_start(ap, fmt);
    uint64_t t = plh_now_ns();
    fprintf(stderr, "[%llu.%03llu] %s %s: ", (unsigned long long)(t / 1000000000ull),
            (unsigned long long)(t / 1000000ull % 1000), lv[level & 3], mod);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static int getrandom_full(void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = getrandom(p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static void sanitize_text(char *dst, const void *src, size_t len)
{
    const uint8_t *s = src;
    for (size_t i = 0; i < len; i++) {
        uint8_t ch = s[i];
        dst[i] = (ch < 0x20 || ch == 0x7f) ? ' ' : (char)ch;
    }
    dst[len] = '\0';
}

/* ------------------------------------------------------------------ loop */
struct watch {
    int           fd;
    int           dead;
    plh_fd_cb     cb;
    plh_timer_cb  tcb;
    void         *data;
    struct watch *next;
};
static struct watch *watches;      /* active watches */
static struct watch *dead_watches; /* freed in reap_closed() after epoll_wait batch */
static int epfd = -1;
static volatile sig_atomic_t quit;

static struct watch *find_watch(int fd)
{
    for (struct watch *w = watches; w; w = w->next)
        if (w->fd == fd && !w->dead) return w;
    return NULL;
}

int plh_loop_add_fd(int fd, uint32_t ev, plh_fd_cb cb, void *data)
{
    if (fd < 0 || epfd < 0) return -1;
    struct watch *w = calloc(1, sizeof *w);
    if (!w) return -1;
    w->fd = fd; w->cb = cb; w->data = data;
    struct epoll_event e = { .events = ev, .data.ptr = w };
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &e) < 0) { free(w); return -1; }
    w->next = watches;
    watches = w;
    return 0;
}

int plh_loop_mod_fd(int fd, uint32_t ev)
{
    if (fd < 0 || epfd < 0) return -1;
    struct watch *w = find_watch(fd);
    if (!w) return -1;
    struct epoll_event e = { .events = ev, .data.ptr = w };
    return epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &e);
}

void plh_loop_del_fd(int fd)
{
    if (fd < 0) return;
    if (epfd >= 0) epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
    for (struct watch **pp = &watches; *pp; pp = &(*pp)->next) {
        if ((*pp)->fd == fd) {
            struct watch *w = *pp;
            *pp = w->next;
            w->dead = 1;
            w->next = dead_watches;
            dead_watches = w;
            break;
        }
    }
}

static void timer_fire(int fd, uint32_t ev, void *data)
{
    (void)ev;
    uint64_t n;
    if (read(fd, &n, sizeof n) != sizeof n) return;
    struct watch *w = find_watch(fd);
    if (w && w->tcb) w->tcb(data);
}

int plh_timer_add(uint64_t first_ns, uint64_t period_ns, plh_timer_cb cb, void *data)
{
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0) return -1;
    if (!first_ns) first_ns = 1;
    struct itimerspec its = {
        .it_value = { (time_t)(first_ns / 1000000000ull), (long)(first_ns % 1000000000ull) },
        .it_interval = { (time_t)(period_ns / 1000000000ull), (long)(period_ns % 1000000000ull) },
    };
    if (timerfd_settime(tfd, 0, &its, NULL) < 0 || plh_loop_add_fd(tfd, EPOLLIN, timer_fire, data) < 0) {
        close(tfd);
        return -1;
    }
    struct watch *w = find_watch(tfd);
    if (w) w->tcb = cb;
    return tfd;
}

void plh_timer_del(int tfd)
{
    if (tfd < 0) return;
    plh_loop_del_fd(tfd);
    close(tfd);
}

/* ------------------------------------------------------------------ services */
static const struct plh_service *services[PLH_SVC_COUNT];
static int service_ok[PLH_SVC_COUNT];

void plh_service_register(const struct plh_service *svc)
{
    if (svc->id > 0 && svc->id < PLH_SVC_COUNT) services[svc->id] = svc;
}

/* ------------------------------------------------------------------ clients */
struct plh_client {
    int       fd;
    int       native;
    int       authed;
    int       pending_in;
    uint32_t  id;
    uint32_t  kind;
    uint64_t  accepted_ns;
    char      name[PLH_NAME_MAX];
    uint8_t  *in;   size_t in_len, in_cap;
    uint8_t  *out;  size_t out_len, out_cap, out_off;
    void     *svc_data[PLH_SVC_COUNT];
    struct plh_client *next;
};
static struct plh_client *clients;
static uint32_t next_client_id = 1;
static uint8_t token[PLH_TOKEN_SIZE];
static int unauthed_count;            /* non-native TCP unauthenticated connections only */
static int pending_in_clients;        /* at least one client hit MAX_FRAMES_PER_TURN with buffered bytes */
static int reserve_fd = -1;           /* spare fd to survive EMFILE */
#define MAX_UNAUTHED        32        /* simultaneous TCP connections without a valid HELLO */
#define AUTH_TIMEOUT_NS     2000000000ull /* time allowed to send a valid HELLO */
#define MAX_FRAMES_PER_TURN 64        /* per-client frame cap per epoll iteration */

static int listen_paused[2] = { -1, -1 };

static int token_equal(const uint8_t *a, const uint8_t *b)
{
    volatile uint8_t d = 0;
    for (int i = 0; i < PLH_TOKEN_SIZE; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

uint32_t plh_client_id(const struct plh_client *c) { return c->id; }
uint32_t plh_client_kind(const struct plh_client *c) { return c->kind; }
int plh_client_is_native(const struct plh_client *c) { return c->native; }
void *plh_client_get_data(struct plh_client *c, int svc) { return (svc >= 0 && svc < PLH_SVC_COUNT) ? c->svc_data[svc] : NULL; }
void plh_client_set_data(struct plh_client *c, int svc, void *d) { if (svc >= 0 && svc < PLH_SVC_COUNT) c->svc_data[svc] = d; }

static void client_close(struct plh_client *c);

static int client_flush(struct plh_client *c)
{
    if (!c || c->fd < 0) return -1;
    while (c->out_off < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            c->out_len = c->out_off = 0;
            client_close(c);
            return -1;
        }
        if (n == 0) {
            c->out_len = c->out_off = 0;
            client_close(c);
            return -1;
        }
        c->out_off += (size_t)n;
    }
    if (c->out_off == c->out_len) {
        c->out_off = c->out_len = 0;
        plh_loop_mod_fd(c->fd, EPOLLIN);
    } else {
        plh_loop_mod_fd(c->fd, EPOLLIN | EPOLLOUT);
    }
    return 0;
}

static int out_reserve(struct plh_client *c, size_t extra)
{
    if (c->out_off && c->out_off == c->out_len) c->out_off = c->out_len = 0;
    if (c->out_off > 0 && (extra > c->out_cap || c->out_len > c->out_cap - extra)) {
        memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
        c->out_len -= c->out_off;
        c->out_off = 0;
    }
    if (extra <= c->out_cap && c->out_len <= c->out_cap - extra) return 0;
    if (extra > (64u << 20) || c->out_len > (64u << 20) - extra) return -1; /* client that no longer reads */
    size_t cap = c->out_cap ? c->out_cap : 65536;
    while (cap < c->out_len + extra) cap *= 2;
    uint8_t *p = realloc(c->out, cap);
    if (!p) return -1;
    c->out = p; c->out_cap = cap;
    return 0;
}

static int send_fds_now(struct plh_client *c, const struct plh_msg_hdr *h, const void *p1, uint32_t s1,
                        const int *fds, int nfds)
{
    if (nfds <= 0 || nfds > 16 || !fds) return -1;
    if (s1 > PLH_MAX_PAYLOAD || (s1 > 0 && !p1)) return -1;
    /* attached fds: drain the queue first, then send this message with SCM_RIGHTS. */
    if (client_flush(c) < 0) return -1;
    if (c->out_len) return -1;
    char cbuf[CMSG_SPACE(sizeof(int) * 16)];
    struct iovec iov[2] = { { (void *)h, sizeof *h }, { (void *)p1, s1 } };
    struct msghdr m = { .msg_iov = iov, .msg_iovlen = s1 ? 2 : 1, .msg_control = cbuf,
                        .msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds) };
    memset(cbuf, 0, sizeof cbuf);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
    memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)nfds);
    size_t total = sizeof *h + s1;
    ssize_t n;
    do {
        n = sendmsg(c->fd, &m, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) return -1;
    if ((size_t)n < total) { /* remainder without fd */
        size_t done = (size_t)n;
        if (out_reserve(c, total - done) < 0) {
            if (done > 0) client_close(c);
            return -1;
        }
        if (done < sizeof *h) {
            memcpy(c->out + c->out_len, (const uint8_t *)h + done, sizeof *h - done);
            c->out_len += sizeof *h - done;
            done = sizeof *h;
        }
        if (total > done && p1) {
            memcpy(c->out + c->out_len, (const uint8_t *)p1 + (done - sizeof *h), total - done);
            c->out_len += total - done;
        }
        if (client_flush(c) < 0) return -1;
    }
    return 0;
}

int plh_send2(struct plh_client *c, uint16_t type, uint16_t flags, uint32_t seq,
              const void *p1, uint32_t s1, const void *p2, uint32_t s2)
{
    if (!c || c->fd < 0) return -1;
    if ((uint64_t)s1 + (uint64_t)s2 > PLH_MAX_PAYLOAD) {
        PLH_WARN("bridge", "client %u: payload too large (%u + %u)", c->id, s1, s2);
        return -1;
    }
    if ((s1 && !p1) || (s2 && !p2)) return -1;
    struct plh_msg_hdr h = { PLH_PROTO_MAGIC, type, flags, s1 + s2, seq };
    if (out_reserve(c, sizeof h + s1 + s2) < 0) { PLH_WARN("bridge", "client %u: output queue full", c->id); return -1; }
    memcpy(c->out + c->out_len, &h, sizeof h); c->out_len += sizeof h;
    if (s1) { memcpy(c->out + c->out_len, p1, s1); c->out_len += s1; }
    if (s2) { memcpy(c->out + c->out_len, p2, s2); c->out_len += s2; }
    return client_flush(c);
}

int plh_send(struct plh_client *c, uint16_t type, uint16_t flags, uint32_t seq,
             const void *payload, uint32_t size, const int *fds, int nfds)
{
    if (!c || c->fd < 0) return -1;
    if (nfds > 0) {
        if (!c->native) return -1;
        struct plh_msg_hdr h = { PLH_PROTO_MAGIC, type, (uint16_t)(flags | PLH_F_HAS_FDS), size, seq };
        return send_fds_now(c, &h, payload, size, fds, nfds);
    }
    return plh_send2(c, type, flags, seq, payload, size, NULL, 0);
}

int plh_reply(struct plh_client *c, const struct plh_msg_hdr *req, const void *payload, uint32_t size)
{
    return plh_send2(c, req->type, PLH_F_REPLY, req->seq, payload, size, NULL, 0);
}

int plh_send_event(struct plh_client *c, uint16_t type, const void *payload, uint32_t size)
{
    return plh_send2(c, type, PLH_F_EVENT, 0, payload, size, NULL, 0);
}

int plh_reply_error(struct plh_client *c, const struct plh_msg_hdr *req, int32_t status, const char *fmt, ...)
{
    struct plh_error e = { .status = status, .req_type = req->type };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e.message, sizeof e.message, fmt, ap);
    va_end(ap);
    return plh_send2(c, PLH_MSG_ERROR, PLH_F_REPLY, req->seq, &e, sizeof e, NULL, 0);
}

static void handle_core(struct plh_client *c, const struct plh_msg_hdr *h, const uint8_t *p)
{
    switch (h->type) {
    case PLH_MSG_HELLO: {
        if (c->authed) {
            plh_reply_error(c, h, PLH_E_PROTO, "duplicate HELLO");
            break;
        }
        struct plh_hello hello = { 0 };
        memcpy(&hello, p, h->size < sizeof hello ? h->size : sizeof hello);
        struct plh_hello_reply r = { .version_major = PLH_PROTO_VERSION_MAJOR,
                                     .version_minor = PLH_PROTO_VERSION_MINOR,
                                     .client_id = c->id, .daemon_time_ns = plh_now_ns(),
                                     .uid = (uint32_t)getuid() };
        if (hello.version_major != PLH_PROTO_VERSION_MAJOR) r.status = PLH_E_VERSION;
        else if (!c->native && !token_equal(hello.token, token)) r.status = PLH_E_AUTH;
        for (int i = 1; i < PLH_SVC_COUNT; i++)
            if (service_ok[i]) r.services |= 1u << i;
        r.services |= 1u;
        size_t nlen = strnlen(hello.name, sizeof c->name - 1);
        sanitize_text(c->name, hello.name, nlen);
        if (!c->name[0]) strcpy(c->name, "?");
        c->kind = hello.client_kind;
        if (r.status) { /* disclose nothing to a rejected client */
            r.services = 0; r.uid = 0; r.client_id = 0; r.daemon_time_ns = 0;
        }
        plh_reply(c, h, &r, sizeof r);
        if (r.status) {
            PLH_WARN("bridge", "client %u (%s) rejected: %d", c->id, c->name, r.status);
            client_flush(c);
            client_close(c);
            return;
        }
        if (!c->native) unauthed_count--;
        c->authed = 1;
        PLH_INFO("bridge", "client %u connected: '%s' type %u pid %u v%u.%u (%s)", c->id, c->name,
                 c->kind, hello.pid, hello.version_major, hello.version_minor, c->native ? "unix" : "tcp");
        break;
    }
    case PLH_MSG_PING: {
        if (h->size > PLH_MAX_PAYLOAD - sizeof(struct plh_pong)) {
            plh_reply_error(c, h, PLH_E_INVAL, "ping payload too large");
            break;
        }
        struct plh_pong pong = { plh_now_ns() };
        plh_send2(c, PLH_MSG_PING, PLH_F_REPLY, h->seq, &pong, sizeof pong, p, h->size);
        break;
    }
    case PLH_MSG_LOG: {
        char msg[1025];
        size_t n = h->size < 1024 ? h->size : 1024;
        sanitize_text(msg, p, n);
        PLH_INFO("client", "%u/%s: %s", c->id, c->name, msg);
        break;
    }
    case PLH_MSG_BYE:
        client_close(c);
        break;
    default:
        plh_reply_error(c, h, PLH_E_UNKNOWN, "unknown message type 0x%04x", h->type);
    }
}

static void dispatch(struct plh_client *c, const struct plh_msg_hdr *h, const uint8_t *p)
{
    int svc = PLH_SERVICE(h->type);
    if (!c->authed && h->type != PLH_MSG_HELLO) {
        PLH_WARN("bridge", "client %u: message 0x%04x before HELLO", c->id, h->type);
        client_close(c);
        return;
    }
    if (svc == PLH_SVC_CORE) { handle_core(c, h, p); return; }
    if (svc < PLH_SVC_COUNT && service_ok[svc] && services[svc]->handle) {
        services[svc]->handle(c, h, p);
        return;
    }
    if (h->seq) plh_reply_error(c, h, PLH_E_UNKNOWN, "service 0x%02x unavailable", svc);
}

/* Process buffered frames in c->in up to MAX_FRAMES_PER_TURN. Returns 1 if c was closed. */
static int client_process_in(struct plh_client *c, int *frames)
{
    size_t off = 0;
    uint32_t id = c->id;
    while (*frames < MAX_FRAMES_PER_TURN && c->in_len - off >= sizeof(struct plh_msg_hdr)) {
        struct plh_msg_hdr h;
        memcpy(&h, c->in + off, sizeof h);
        if (h.magic != PLH_PROTO_MAGIC || h.size > PLH_MAX_PAYLOAD) {
            PLH_WARN("bridge", "client %u: invalid frame (magic %08x size %u)", c->id, h.magic, h.size);
            client_close(c);
            return 1;
        }
        if (!c->authed && (h.type != PLH_MSG_HELLO || h.size > 4096)) {
            PLH_WARN("bridge", "client %u: invalid pre-auth frame (type 0x%04x size %u)", c->id, h.type, h.size);
            client_close(c);
            return 1;
        }
        if (c->in_len - off < sizeof h + h.size) break;
        /* payload aligned to 8 for services */
        uint8_t stackbuf[4096] __attribute__((aligned(8)));
        uint8_t *pl = h.size <= sizeof stackbuf ? stackbuf : malloc(h.size);
        if (!pl) { client_close(c); return 1; }
        if (h.size) memcpy(pl, c->in + off + sizeof h, h.size);
        off += sizeof h + h.size;
        dispatch(c, &h, pl);
        if (pl != stackbuf) free(pl);
        /* the client may have been closed by the service */
        struct plh_client *it;
        for (it = clients; it && it != c; it = it->next) ;
        if (!it || it->id != id || c->fd < 0) return 1;
        (*frames)++;
    }
    if (off > 0) {
        memmove(c->in, c->in + off, c->in_len - off);
        c->in_len -= off;
    }
    if (*frames >= MAX_FRAMES_PER_TURN && c->in_len >= sizeof(struct plh_msg_hdr)) {
        c->pending_in = 1;
        pending_in_clients = 1;
    } else {
        c->pending_in = 0;
    }
    return 0;
}

static void client_io(int fd, uint32_t ev, void *data)
{
    struct plh_client *c = data;
    (void)fd;
    if (ev & EPOLLOUT) {
        if (client_flush(c) < 0) return;
    }
    if ((ev & (EPOLLERR | EPOLLHUP)) && !(ev & EPOLLIN)) { client_close(c); return; }
    if (!(ev & EPOLLIN)) return;
    int frames = 0;
    if (c->pending_in) {
        if (client_process_in(c, &frames) || frames >= MAX_FRAMES_PER_TURN) return;
    }
    while (frames < MAX_FRAMES_PER_TURN) {
        size_t want = c->authed ? 65536 : 4096;
        if (c->in_cap - c->in_len < want) {
            size_t cap = c->in_cap ? c->in_cap * 2 : (c->authed ? 131072 : 8192);
            if (cap < c->in_len + want) cap = c->in_len + want;
            uint8_t *p = realloc(c->in, cap);
            if (!p) { client_close(c); return; }
            c->in = p; c->in_cap = cap;
        }
        ssize_t n = recv(c->fd, c->in + c->in_len, c->in_cap - c->in_len, 0);
        if (n == 0) { client_close(c); return; }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            client_close(c);
            return;
        }
        c->in_len += (size_t)n;
        if (client_process_in(c, &frames)) return;
    }
}

static struct plh_client *closing; /* deferred release */

static void client_close(struct plh_client *c)
{
    if (c->fd < 0) return;
    if (!c->authed && !c->native) unauthed_count--;
    if (c->authed) PLH_INFO("bridge", "client %u (%s) disconnected", c->id, c->name);
    for (int i = 1; i < PLH_SVC_COUNT; i++)
        if (service_ok[i] && services[i]->client_gone) services[i]->client_gone(c);
    plh_loop_del_fd(c->fd);
    close(c->fd);
    c->fd = -1;
    c->pending_in = 0;
    struct plh_client **pp;
    for (pp = &clients; *pp; pp = &(*pp)->next)
        if (*pp == c) { *pp = c->next; break; }
    c->next = closing;
    closing = c;
}

static void auth_timeout_cb(void *d)
{
    (void)d;
    if (reserve_fd < 0) reserve_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    for (int i = 0; i < 2; i++)
        if (listen_paused[i] >= 0) { plh_loop_mod_fd(listen_paused[i], EPOLLIN); listen_paused[i] = -1; }
    uint64_t now = plh_now_ns();
    struct plh_client *c = clients;
    while (c) {
        struct plh_client *n = c->next;
        if (!c->authed && now - c->accepted_ns > AUTH_TIMEOUT_NS) client_close(c);
        c = n;
    }
}

static void reap_closed(void)
{
    while (closing) {
        struct plh_client *c = closing;
        closing = c->next;
        free(c->in); free(c->out); free(c);
    }
    while (dead_watches) {
        struct watch *w = dead_watches;
        dead_watches = w->next;
        free(w);
    }
}

static void accept_cb(int lfd, uint32_t ev, void *data)
{
    (void)ev;
    int native = data != NULL;
    for (int iter = 0; iter < 256; iter++) {
        int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if ((errno == EMFILE || errno == ENFILE) && reserve_fd >= 0) {
                /* out of descriptors: release the spare, accept and close, take the spare back */
                close(reserve_fd);
                fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
                if (fd >= 0) close(fd);
                reserve_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
                PLH_WARN("bridge", "out of descriptors (EMFILE): connection refused");
                continue;
            }
            if (errno == EMFILE || errno == ENFILE) {
                /* no spare: stop listening, the timer re-arms it (avoids a busy epoll loop) */
                plh_loop_mod_fd(lfd, 0);
                listen_paused[native ? 1 : 0] = lfd;
            }
            return; /* EAGAIN or transient error */
        }
        if (native) {
            struct ucred cr; socklen_t l = sizeof cr;
            if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) < 0 || cr.uid != getuid()) {
                PLH_WARN("bridge", "unix connection from another uid refused");
                close(fd);
                continue;
            }
        } else {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            if (unauthed_count >= MAX_UNAUTHED) {
                /* evict the oldest idle non-native unauthenticated TCP connection; never evict native clients */
                struct plh_client *old_idle = NULL;
                struct plh_client *old_any = NULL;
                for (struct plh_client *it = clients; it; it = it->next) {
                    if (!it->native && !it->authed && it->fd >= 0) {
                        old_any = it; /* list: most recent first */
                        if (it->in_len == 0) old_idle = it;
                    }
                }
                struct plh_client *victim = old_idle ? old_idle : old_any;
                if (victim) {
                    client_close(victim);
                } else {
                    close(fd);
                    continue;
                }
            }
        }
        struct plh_client *c = calloc(1, sizeof *c);
        if (!c) { close(fd); continue; }
        uint32_t cid = next_client_id++;
        if (cid == 0) cid = next_client_id++;
        c->fd = fd; c->native = native; c->id = cid;
        c->accepted_ns = plh_now_ns();
        strcpy(c->name, "?");
        if (plh_loop_add_fd(fd, EPOLLIN, client_io, c) < 0) { close(fd); free(c); continue; }
        c->next = clients;
        clients = c;
        if (!native) unauthed_count++;
    }
}

/* ------------------------------------------------------------------ shm */
int plh_shm_create(struct plh_shm *shm, const char *tag, uint64_t size)
{
    static unsigned counter;
    if (!shm || !tag || !*tag || size == 0) return -1;
    memset(shm, 0, sizeof *shm);
    shm->fd = -1;
    for (int tries = 0; tries < 100; tries++) {
        uint64_t rnd = 0;
        if (getrandom_full(&rnd, sizeof rnd) < 0) {
            shm->name[0] = 0;
            return -1;
        }
        int nl = snprintf(shm->name, sizeof shm->name, "plh-%u-%s-%d-%u-%016llx",
                          (unsigned)getuid(), tag, (int)getpid(), counter++, (unsigned long long)rnd);
        if (nl < 0 || (size_t)nl >= sizeof shm->name) {
            shm->name[0] = 0;
            return -1;
        }
        char path[128];
        int pl = snprintf(path, sizeof path, "/dev/shm/%s", shm->name);
        if (pl < 0 || (size_t)pl >= sizeof path) {
            shm->name[0] = 0;
            return -1;
        }
        shm->fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (shm->fd >= 0) break;
        if (errno != EEXIST) {
            shm->name[0] = 0;
            return -1;
        }
    }
    if (shm->fd < 0) {
        shm->name[0] = 0;
        return -1;
    }
    if (ftruncate(shm->fd, (off_t)size) < 0) goto fail;
    shm->map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm->fd, 0);
    if (shm->map == MAP_FAILED) { shm->map = NULL; goto fail; }
    shm->size = size;
    return 0;
fail:
    plh_shm_destroy(shm);
    return -1;
}

void plh_shm_destroy(struct plh_shm *shm)
{
    if (shm->map) munmap(shm->map, shm->size);
    if (shm->fd >= 0) close(shm->fd);
    if (shm->name[0]) {
        char path[128];
        int pl = snprintf(path, sizeof path, "/dev/shm/%s", shm->name);
        if (pl > 0 && (size_t)pl < sizeof path) unlink(path);
    }
    memset(shm, 0, sizeof *shm);
    shm->fd = -1;
}

/* ------------------------------------------------------------------ main */
static void on_signal(int s) { (void)s; quit = 1; }

static int write_file(const char *dir, const char *name, const void *data, size_t len)
{
    char tmp[512], path[512];
    int pl = snprintf(path, sizeof path, "%s/%s", dir, name);
    int tl = snprintf(tmp, sizeof tmp, "%s/.%s.tmp", dir, name);
    if (pl < 0 || (size_t)pl >= sizeof path || tl < 0 || (size_t)tl >= sizeof tmp) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    const uint8_t *p = data;
    size_t rem = len;
    while (rem > 0) {
        ssize_t n = write(fd, p, rem);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            unlink(tmp);
            errno = e;
            return -1;
        }
        if (n == 0) {
            close(fd);
            unlink(tmp);
            errno = EIO;
            return -1;
        }
        p += (size_t)n;
        rem -= (size_t)n;
    }
    if (close(fd) < 0) {
        int e = errno;
        unlink(tmp);
        errno = e;
        return -1;
    }
    if (rename(tmp, path) < 0) {
        int e = errno;
        unlink(tmp);
        errno = e;
        return -1;
    }
    return 0;
}

static void unlink_in_dir(const char *dir, const char *name)
{
    char p[512];
    int pl = snprintf(p, sizeof p, "%s/%s", dir, name);
    if (pl > 0 && (size_t)pl < sizeof p) unlink(p);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: plh-bridge [-v] [--port N] [--runtime-dir DIR] [--capture-backend auto|portal|kwin|x11|test]\n"
            "  Listens on $XDG_RUNTIME_DIR/plh-bridge/bridge.sock (native) and 127.0.0.1:port (PE/Wine).\n");
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "port", required_argument, 0, 'p' }, { "runtime-dir", required_argument, 0, 'r' },
        { "capture-backend", required_argument, 0, 'b' }, { "verbose", no_argument, 0, 'v' },
        { "help", no_argument, 0, 'h' }, { 0, 0, 0, 0 } };
    static char rdir[256];
    int o;
    int rc = 1;
    int lock_fd = -1, ufd = -1, tfd = -1, auth_tfd = -1;
    int sock_created = 0, token_written = 0, port_written = 0;
    char sock_path[300] = { 0 };

    umask(0077);
    setvbuf(stderr, NULL, _IOLBF, 0);

    if (getenv("PLH_CAPTURE_BACKEND")) plh_cfg.cap_backend = getenv("PLH_CAPTURE_BACKEND");
    while ((o = getopt_long(argc, argv, "vp:r:b:h", opts, NULL)) != -1) {
        switch (o) {
        case 'v': plh_cfg.verbose++; break;
        case 'p': {
            char *end = NULL;
            errno = 0;
            long v = strtol(optarg, &end, 10);
            if (errno != 0 || !end || end == optarg || *end != '\0' || v < 0 || v > 65535) {
                PLH_ERR("bridge", "invalid --port '%s' (expected 0..65535)", optarg);
                return 2;
            }
            plh_cfg.tcp_port = (int)v;
            break;
        }
        case 'r': plh_cfg.runtime_dir = optarg; break;
        case 'b': plh_cfg.cap_backend = optarg; break;
        default: usage(); return o == 'h' ? 0 : 2;
        }
    }
    if (!plh_cfg.runtime_dir) {
        const char *x = getenv("XDG_RUNTIME_DIR");
        if (!x || !*x) { PLH_ERR("bridge", "XDG_RUNTIME_DIR not set"); return 1; }
        int rl = snprintf(rdir, sizeof rdir, "%s/%s", x, PLH_RUNTIME_SUBDIR);
        if (rl < 0 || (size_t)rl >= sizeof rdir) { PLH_ERR("bridge", "runtime dir path too long"); return 1; }
    } else {
        int rl = snprintf(rdir, sizeof rdir, "%s", plh_cfg.runtime_dir);
        if (rl < 0 || (size_t)rl >= sizeof rdir) { PLH_ERR("bridge", "runtime dir path too long"); return 1; }
    }
    size_t rlen = strlen(rdir);
    while (rlen > 1 && rdir[rlen - 1] == '/') rdir[--rlen] = '\0';
    plh_cfg.runtime_dir = rdir;

    if (mkdir(plh_cfg.runtime_dir, 0700) < 0 && errno != EEXIST) { PLH_ERR("bridge", "mkdir %s: %m", plh_cfg.runtime_dir); return 1; }
    struct stat st;
    if (lstat(plh_cfg.runtime_dir, &st) < 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode) ||
        st.st_uid != getuid() || (st.st_mode & 077)) {
        PLH_ERR("bridge", "%s must be a 0700 directory owned by the user", plh_cfg.runtime_dir);
        return 1;
    }

    /* single-instance lockfile */
    char lock_path[300];
    int ll = snprintf(lock_path, sizeof lock_path, "%s/bridge.lock", plh_cfg.runtime_dir);
    if (ll < 0 || (size_t)ll >= sizeof lock_path) { PLH_ERR("bridge", "lock path too long"); return 1; }
    lock_fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0) { PLH_ERR("bridge", "open %s: %m", lock_path); return 1; }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) < 0) {
        PLH_ERR("bridge", "a plh-bridge instance is already running (%s locked)", lock_path);
        close(lock_fd);
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) { PLH_ERR("bridge", "epoll_create1: %m"); goto fail; }

    int sl = snprintf(sock_path, sizeof sock_path, "%s/%s", plh_cfg.runtime_dir, PLH_SOCKET_NAME);
    struct sockaddr_un ua = { .sun_family = AF_UNIX };
    if (sl < 0 || (size_t)sl >= sizeof sock_path || (size_t)sl >= sizeof ua.sun_path) {
        PLH_ERR("bridge", "socket path too long");
        goto fail;
    }
    strcpy(ua.sun_path, sock_path);
    unlink(sock_path);
    ufd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (ufd < 0) { PLH_ERR("bridge", "unix socket: %m"); goto fail; }
    if (bind(ufd, (struct sockaddr *)&ua, sizeof ua) < 0 || listen(ufd, SOMAXCONN) < 0) {
        PLH_ERR("bridge", "listen %s: %m", sock_path);
        goto fail;
    }
    sock_created = 1;
    if (chmod(sock_path, 0600) < 0) {
        PLH_ERR("bridge", "chmod %s: %m", sock_path);
        goto fail;
    }

    tfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (tfd < 0) { PLH_ERR("bridge", "tcp socket: %m"); goto fail; }
    int one = 1;
    setsockopt(tfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in ta = { .sin_family = AF_INET, .sin_port = htons((uint16_t)plh_cfg.tcp_port),
                              .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t tl = sizeof ta;
    if (bind(tfd, (struct sockaddr *)&ta, sizeof ta) < 0 || listen(tfd, SOMAXCONN) < 0 ||
        getsockname(tfd, (struct sockaddr *)&ta, &tl) < 0) {
        PLH_ERR("bridge", "TCP listen: %m");
        goto fail;
    }

    if (getrandom_full(token, sizeof token) < 0) { PLH_ERR("bridge", "getrandom: %m"); goto fail; }

    for (int i = 1; i < PLH_SVC_COUNT; i++) {
        if (!services[i]) continue;
        service_ok[i] = !services[i]->init || services[i]->init() == 0;
        PLH_INFO("bridge", "service %s: %s", services[i]->name, service_ok[i] ? "active" : "UNAVAILABLE");
    }

    reserve_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    auth_tfd = plh_timer_add(500000000ull, 500000000ull, auth_timeout_cb, NULL);
    if (auth_tfd < 0) { PLH_ERR("bridge", "plh_timer_add: %m"); goto fail; }
    if (plh_loop_add_fd(ufd, EPOLLIN, accept_cb, (void *)1) < 0 ||
        plh_loop_add_fd(tfd, EPOLLIN, accept_cb, NULL) < 0) {
        PLH_ERR("bridge", "plh_loop_add_fd: %m");
        goto fail;
    }

    /* Publish token and port only after services and listeners are fully armed. */
    char portbuf[16];
    int pl = snprintf(portbuf, sizeof portbuf, "%u\n", ntohs(ta.sin_port));
    if (pl < 0 || (size_t)pl >= sizeof portbuf ||
        write_file(plh_cfg.runtime_dir, PLH_TOKEN_FILE, token, sizeof token) < 0) {
        PLH_ERR("bridge", "writing token: %m");
        goto fail;
    }
    token_written = 1;
    if (write_file(plh_cfg.runtime_dir, PLH_PORT_FILE, portbuf, (size_t)pl) < 0) {
        PLH_ERR("bridge", "writing port: %m");
        goto fail;
    }
    port_written = 1;

    PLH_INFO("bridge", "ready: unix %s, tcp 127.0.0.1:%u, protocol %d.%d", sock_path, ntohs(ta.sin_port),
             PLH_PROTO_VERSION_MAJOR, PLH_PROTO_VERSION_MINOR);
    fflush(stderr);

    while (!quit) {
        struct epoll_event evs[64];
        int timeout = pending_in_clients ? 0 : -1;
        int n = epoll_wait(epfd, evs, 64, timeout);
        if (n < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < n; i++) {
            struct watch *w = evs[i].data.ptr;
            if (w && !w->dead && w->cb) w->cb(w->fd, evs[i].events, w->data);
        }
        reap_closed();
        if (pending_in_clients && !quit) {
            pending_in_clients = 0;
            for (struct plh_client *c = clients; c; ) {
                struct plh_client *next = c->next;
                if (c->fd >= 0 && c->pending_in) {
                    int frames = 0;
                    client_process_in(c, &frames);
                }
                c = next;
            }
            reap_closed();
        }
    }

    PLH_INFO("bridge", "stopping");
    rc = 0;
fail:
    while (clients) client_close(clients);
    if (auth_tfd >= 0) plh_timer_del(auth_tfd);
    if (ufd >= 0) { plh_loop_del_fd(ufd); close(ufd); }
    if (tfd >= 0) { plh_loop_del_fd(tfd); close(tfd); }
    reap_closed();
    for (int i = PLH_SVC_COUNT - 1; i > 0; i--)
        if (service_ok[i] && services[i]->fini) services[i]->fini();
    if (epfd >= 0) { close(epfd); epfd = -1; }
    if (reserve_fd >= 0) { close(reserve_fd); reserve_fd = -1; }
    if (sock_created) unlink(sock_path);
    if (port_written) unlink_in_dir(plh_cfg.runtime_dir, PLH_PORT_FILE);
    if (token_written) unlink_in_dir(plh_cfg.runtime_dir, PLH_TOKEN_FILE);
    explicit_bzero(token, sizeof token);
    if (lock_fd >= 0) close(lock_fd);
    return rc;
}
