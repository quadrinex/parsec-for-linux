/* backend_portal.c — capture via xdg-desktop-portal ScreenCast (+ PipeWire), persist_mode=2.
 * Owner: capture. *** NOT TESTED on this machine: compiled only, no approval dialog
 * has been triggered. *** Serves GNOME, wlroots (xdg-desktop-portal-wlr), KDE as fallback.
 * Per stream: CreateSession -> SelectSources(monitor, cursor as metadata, persist_mode=2, token)
 * -> Start (dialog the first time) -> OpenPipeWireRemote -> PipeWire consumer.
 * Restore token: ~/.config/parsec-linux-host/portal-<output>.token (0600).
 * D-Bus through sd-bus (libsystemd), integrated into the daemon loop. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <systemd/sd-bus.h>
#include "pw_consumer.h"

#define MOD "portal"
#define PD "org.freedesktop.portal.Desktop"
#define PO "/org/freedesktop/portal/desktop"
#define SC "org.freedesktop.portal.ScreenCast"

enum step { ST_CREATE, ST_SELECT, ST_START, ST_OPEN_PW, ST_DONE };

struct portal_be {
    struct cap_stream *s;
    enum step step;
    sd_bus_slot *resp;           /* Response signal of the request in progress */
    sd_bus_slot *call_slot;      /* in-flight async D-Bus method call */
    char  token[40];
    char  session[256];
    uint32_t cursor_mode;
    int   cursor_fallback_tried;
    uint32_t pending_node;
    struct cap_pw *pw;
    int   pwfd;
    int   dead;
    struct portal_be *next;
};

static sd_bus *bus;
static int bus_fd = -1;
static unsigned counter;
static struct portal_be *pstreams;

static void fail(struct portal_be *b, int status, const char *msg);
static void do_select(struct portal_be *b);
static void bus_io(int fd, uint32_t ev, void *d);

static void bus_rearm(void)
{
    if (bus && bus_fd >= 0) plh_loop_mod_fd(bus_fd, (uint32_t)sd_bus_get_events(bus) | EPOLLIN);
}

static void bus_reset(void)
{
    if (bus_fd >= 0) {
        plh_loop_del_fd(bus_fd);
        bus_fd = -1;
    }
    for (struct portal_be *b = pstreams; b; b = b->next) {
        b->call_slot = sd_bus_slot_unref(b->call_slot);
        b->resp = sd_bus_slot_unref(b->resp);
    }
    if (bus) {
        sd_bus_flush_close_unref(bus);
        bus = NULL;
    }
    for (struct portal_be *b = pstreams; b; b = b->next) {
        if (!b->dead && b->step != ST_DONE)
            fail(b, PLH_E_IO, "D-Bus connection lost");
    }
}

static void bus_io(int fd, uint32_t ev, void *d)
{
    (void)fd; (void)d;
    if (!bus) return;
    int r = 0;
    while (bus && (r = sd_bus_process(bus, NULL)) > 0) {}
    if (r < 0 || (ev & (EPOLLERR | EPOLLHUP))) {
        PLH_ERR(MOD, "D-Bus connection lost: %s", r < 0 ? strerror(-r) : "HUP/ERR");
        bus_reset();
        return;
    }
    bus_rearm();
}

static int bus_get(void)
{
    if (bus) return 0;
    if (sd_bus_open_user(&bus) < 0 || !bus) { bus = NULL; return PLH_E_IO; }
    bus_fd = sd_bus_get_fd(bus);
    if (bus_fd < 0 || plh_loop_add_fd(bus_fd, EPOLLIN, bus_io, NULL) < 0) {
        sd_bus_flush_close_unref(bus);
        bus = NULL;
        bus_fd = -1;
        return PLH_E_IO;
    }
    return 0;
}

/* ---- D-Bus helpers ---- */
static void make_token(struct portal_be *b, char *t, size_t n)
{
    snprintf(t, n, "plh%d_%u_%u", (int)getpid(), b->s->id, ++counter);
}
static int add_str(sd_bus_message *m, const char *k, const char *v)
{
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", k);
    if (r < 0) return r;
    r = sd_bus_message_append(m, "v", "s", v);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}
static int add_u32(sd_bus_message *m, const char *k, uint32_t v)
{
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", k);
    if (r < 0) return r;
    r = sd_bus_message_append(m, "v", "u", v);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}
static int add_bool(sd_bus_message *m, const char *k, int v)
{
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", k);
    if (r < 0) return r;
    r = sd_bus_message_append(m, "v", "b", v);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static void fail(struct portal_be *b, int status, const char *msg)
{
    PLH_ERR(MOD, "stream %u: %s", b->s->id, msg);
    b->dead = 1;
    cap_stream_state(b->s, PLH_CAP_STATE_ERROR, status, msg);
}

static int on_response(sd_bus_message *m, void *ud, sd_bus_error *err);

/* subscribes to the reply of the request whose token is `tok`, before calling the method */
static int watch(struct portal_be *b, const char *tok)
{
    char sender[128], path[512];
    const char *u = NULL;
    int r = sd_bus_get_unique_name(bus, &u);
    if (r < 0 || !u || !u[0]) return r < 0 ? r : -EINVAL;
    snprintf(sender, sizeof sender, "%s", u + 1);
    for (char *c = sender; *c; c++) if (*c == '.') *c = '_';
    snprintf(path, sizeof path, PO "/request/%s/%s", sender, tok);
    b->resp = sd_bus_slot_unref(b->resp);
    return sd_bus_match_signal(bus, &b->resp, PD, path, "org.freedesktop.portal.Request", "Response", on_response, b);
}

static int reply_check(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    struct portal_be *b = ud;
    (void)err;
    b->call_slot = sd_bus_slot_unref(b->call_slot);
    if (b->dead) return 0;
    if (sd_bus_message_is_method_error(m, NULL)) {
        const sd_bus_error *e = sd_bus_message_get_error(m);
        if (b->step == ST_SELECT && b->cursor_mode == 4u && !b->cursor_fallback_tried) {
            PLH_WARN(MOD, "stream %u: SelectSources rejected cursor_mode=4 (%s), retrying with cursor_mode=2 (embedded)",
                     b->s->id, e && e->message ? e->message : "D-Bus error");
            b->cursor_mode = 2u;
            b->cursor_fallback_tried = 1;
            do_select(b);
            bus_rearm();
            return 0;
        }
        char msg[200];
        snprintf(msg, sizeof msg, "portal: %s", e && e->message ? e->message : "D-Bus error");
        fail(b, PLH_E_PERM, msg);
    }
    return 0;
}

static void do_create(struct portal_be *b)
{
    char tok[40], stok[40];
    make_token(b, tok, sizeof tok);
    make_token(b, stok, sizeof stok);
    sd_bus_message *m = NULL;
    if (watch(b, tok) < 0 ||
        sd_bus_message_new_method_call(bus, &m, PD, PO, SC, "CreateSession") < 0 ||
        sd_bus_message_open_container(m, 'a', "{sv}") < 0 ||
        add_str(m, "handle_token", tok) < 0 ||
        add_str(m, "session_handle_token", stok) < 0 ||
        sd_bus_message_close_container(m) < 0) {
        sd_bus_message_unref(m);
        fail(b, PLH_E_IO, "CreateSession build failed");
        return;
    }
    b->call_slot = sd_bus_slot_unref(b->call_slot);
    int r = sd_bus_call_async(bus, &b->call_slot, m, reply_check, b, 0);
    sd_bus_message_unref(m);
    if (r < 0) fail(b, PLH_E_IO, "CreateSession call failed");
}

static void do_select(struct portal_be *b)
{
    char tok[40], rt[256] = "";
    make_token(b, tok, sizeof tok);
    sd_bus_message *m = NULL;
    if (watch(b, tok) < 0 ||
        sd_bus_message_new_method_call(bus, &m, PD, PO, SC, "SelectSources") < 0 ||
        sd_bus_message_append(m, "o", b->session) < 0 ||
        sd_bus_message_open_container(m, 'a', "{sv}") < 0 ||
        add_str(m, "handle_token", tok) < 0 ||
        add_u32(m, "types", 1) < 0 || /* MONITOR */
        add_bool(m, "multiple", 0) < 0 ||
        add_u32(m, "cursor_mode", b->cursor_mode) < 0 || /* 4 = metadata, fallback 2 = embedded */
        add_u32(m, "persist_mode", 2) < 0 || /* until revoked */
        (cap_token_load(b->s->out.name, rt, sizeof rt) && add_str(m, "restore_token", rt) < 0) ||
        sd_bus_message_close_container(m) < 0) {
        sd_bus_message_unref(m);
        fail(b, PLH_E_IO, "SelectSources build failed");
        return;
    }
    b->call_slot = sd_bus_slot_unref(b->call_slot);
    int r = sd_bus_call_async(bus, &b->call_slot, m, reply_check, b, 0);
    sd_bus_message_unref(m);
    if (r < 0) fail(b, PLH_E_IO, "SelectSources call failed");
}

static void do_start(struct portal_be *b)
{
    char tok[40];
    make_token(b, tok, sizeof tok);
    sd_bus_message *m = NULL;
    if (watch(b, tok) < 0 ||
        sd_bus_message_new_method_call(bus, &m, PD, PO, SC, "Start") < 0 ||
        sd_bus_message_append(m, "os", b->session, "") < 0 ||
        sd_bus_message_open_container(m, 'a', "{sv}") < 0 ||
        add_str(m, "handle_token", tok) < 0 ||
        sd_bus_message_close_container(m) < 0) {
        sd_bus_message_unref(m);
        fail(b, PLH_E_IO, "Start build failed");
        return;
    }
    b->call_slot = sd_bus_slot_unref(b->call_slot);
    int r = sd_bus_call_async(bus, &b->call_slot, m, reply_check, b, 0);
    sd_bus_message_unref(m);
    if (r < 0) fail(b, PLH_E_IO, "Start call failed");
}

static int on_open_pw_reply(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    struct portal_be *b = ud;
    (void)err;
    b->call_slot = sd_bus_slot_unref(b->call_slot);
    if (b->dead) return 0;
    if (sd_bus_message_is_method_error(m, NULL)) {
        const sd_bus_error *e = sd_bus_message_get_error(m);
        char msg[200];
        snprintf(msg, sizeof msg, "OpenPipeWireRemote: %s", e && e->message ? e->message : "D-Bus error");
        fail(b, PLH_E_IO, msg);
        return 0;
    }
    int fd = -1;
    if (sd_bus_message_read(m, "h", &fd) < 0 || fd < 0) {
        fail(b, PLH_E_IO, "OpenPipeWireRemote: missing fd");
        return 0;
    }
    b->pwfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (b->pwfd < 0) {
        fail(b, PLH_E_IO, "OpenPipeWireRemote: dup fd failed");
        return 0;
    }
    b->step = ST_DONE;
    char t[16];
    snprintf(t, sizeof t, "%u", b->pending_node);
    b->pw = cap_pw_start(b->s, b->pwfd, t, b->pending_node);
    if (!b->pw) fail(b, PLH_E_IO, "PipeWire (portal fd)");
    else PLH_INFO(MOD, "stream %u: PipeWire node %u via the portal", b->s->id, b->pending_node);
    return 0;
}

static void do_open_pw(struct portal_be *b, uint32_t node)
{
    sd_bus_message *m = NULL;
    b->pending_node = node;
    if (sd_bus_message_new_method_call(bus, &m, PD, PO, SC, "OpenPipeWireRemote") < 0 ||
        sd_bus_message_append(m, "o", b->session) < 0 ||
        sd_bus_message_open_container(m, 'a', "{sv}") < 0 ||
        sd_bus_message_close_container(m) < 0) {
        sd_bus_message_unref(m);
        fail(b, PLH_E_IO, "OpenPipeWireRemote build failed");
        return;
    }
    b->call_slot = sd_bus_slot_unref(b->call_slot);
    int r = sd_bus_call_async(bus, &b->call_slot, m, on_open_pw_reply, b, 5000000);
    sd_bus_message_unref(m);
    if (r < 0) fail(b, PLH_E_IO, "OpenPipeWireRemote call failed");
}

static int on_response(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    struct portal_be *b = ud;
    (void)err;
    if (b->dead) return 0;
    uint32_t code = 2;
    char session[256] = "", restore[256] = "";
    uint32_t node = 0;
    int have_node = 0;
    int have_size = 0, have_pos = 0;
    int32_t stream_w = 0, stream_h = 0, stream_x = 0, stream_y = 0;
    int best_score = -1;
    if (sd_bus_message_read(m, "u", &code) < 0) { fail(b, PLH_E_PROTO, "unreadable reply"); return 0; }
    if (code != 0) {
        if (b->step == ST_SELECT && b->cursor_mode == 4u && !b->cursor_fallback_tried) {
            PLH_WARN(MOD, "stream %u: SelectSources failed with cursor_mode=4 (code=%u), retrying with cursor_mode=2 (embedded)",
                     b->s->id, code);
            b->cursor_mode = 2u;
            b->cursor_fallback_tried = 1;
            do_select(b);
            bus_rearm();
            return 0;
        }
        fail(b, PLH_E_PERM, code == 1 ? "capture refused by the user" : "portal: request failed");
        return 0;
    }
    if (sd_bus_message_enter_container(m, 'a', "{sv}") > 0) {
        const char *k;
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            if (sd_bus_message_read(m, "s", &k) < 0) {
                sd_bus_message_exit_container(m);
                break;
            }
            if (!strcmp(k, "session_handle") || !strcmp(k, "restore_token")) {
                const char *v = NULL;
                if (sd_bus_message_enter_container(m, 'v', "s") > 0) {
                    sd_bus_message_read(m, "s", &v);
                    sd_bus_message_exit_container(m);
                } else if (!strcmp(k, "session_handle") && sd_bus_message_enter_container(m, 'v', "o") > 0) {
                    sd_bus_message_read(m, "o", &v);
                    sd_bus_message_exit_container(m);
                } else {
                    sd_bus_message_skip(m, "v");
                }
                if (v) snprintf(!strcmp(k, "restore_token") ? restore : session,
                                !strcmp(k, "restore_token") ? sizeof restore : sizeof session, "%s", v);
            } else if (!strcmp(k, "streams")) {
                if (sd_bus_message_enter_container(m, 'v', "a(ua{sv})") > 0) {
                    if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") > 0) {
                        while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0) {
                            uint32_t s_node = 0;
                            int s_ok = (sd_bus_message_read(m, "u", &s_node) >= 0);
                            int s_have_pos = 0, s_have_size = 0;
                            int32_t sx = 0, sy = 0, sw = 0, sh = 0;
                            char s_id[PLH_NAME_MAX] = "";
                            if (sd_bus_message_enter_container(m, 'a', "{sv}") > 0) {
                                const char *sk;
                                while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                                    if (sd_bus_message_read(m, "s", &sk) < 0) {
                                        sd_bus_message_exit_container(m);
                                        break;
                                    }
                                    if (!strcmp(sk, "position")) {
                                        if (sd_bus_message_enter_container(m, 'v', "(ii)") > 0) {
                                            if (sd_bus_message_enter_container(m, 'r', "ii") > 0) {
                                                if (sd_bus_message_read(m, "ii", &sx, &sy) >= 0)
                                                    s_have_pos = 1;
                                                sd_bus_message_exit_container(m);
                                            }
                                            sd_bus_message_exit_container(m);
                                        } else {
                                            sd_bus_message_skip(m, "v");
                                        }
                                    } else if (!strcmp(sk, "size")) {
                                        if (sd_bus_message_enter_container(m, 'v', "(ii)") > 0) {
                                            if (sd_bus_message_enter_container(m, 'r', "ii") > 0) {
                                                if (sd_bus_message_read(m, "ii", &sw, &sh) >= 0 && sw > 0 && sh > 0)
                                                    s_have_size = 1;
                                                sd_bus_message_exit_container(m);
                                            }
                                            sd_bus_message_exit_container(m);
                                        } else {
                                            sd_bus_message_skip(m, "v");
                                        }
                                    } else if (!strcmp(sk, "id")) {
                                        const char *iv = NULL;
                                        if (sd_bus_message_enter_container(m, 'v', "s") > 0) {
                                            if (sd_bus_message_read(m, "s", &iv) >= 0 && iv)
                                                snprintf(s_id, sizeof s_id, "%s", iv);
                                            sd_bus_message_exit_container(m);
                                        } else {
                                            sd_bus_message_skip(m, "v");
                                        }
                                    } else {
                                        /* source_type, mapping_id, or compositor-specific keys */
                                        sd_bus_message_skip(m, "v");
                                    }
                                    sd_bus_message_exit_container(m);
                                }
                                sd_bus_message_exit_container(m);
                            }
                            sd_bus_message_exit_container(m);
                            if (s_ok) {
                                int score = 0;
                                if (s_id[0] && !strcmp(s_id, b->s->out.name)) score += 4;
                                if (s_have_pos && sx == b->s->out.x && sy == b->s->out.y) score += 2;
                                if (s_have_size && (uint32_t)sw == b->s->out.width && (uint32_t)sh == b->s->out.height)
                                    score += 1;
                                if (!have_node || score > best_score) {
                                    have_node = 1;
                                    best_score = score;
                                    node = s_node;
                                    have_pos = s_have_pos;
                                    have_size = s_have_size;
                                    stream_x = sx;
                                    stream_y = sy;
                                    stream_w = sw;
                                    stream_h = sh;
                                }
                            }
                        }
                        sd_bus_message_exit_container(m);
                    }
                    sd_bus_message_exit_container(m);
                } else {
                    sd_bus_message_skip(m, "v");
                }
            } else {
                sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }
    switch (b->step) {
    case ST_CREATE:
        if (!session[0]) { fail(b, PLH_E_PROTO, "no session_handle"); return 0; }
        snprintf(b->session, sizeof b->session, "%s", session);
        b->step = ST_SELECT;
        do_select(b);
        break;
    case ST_SELECT:
        b->step = ST_START;
        do_start(b); /* the approval dialog, if the token is missing or revoked, appears here */
        break;
    case ST_START: {
        if (restore[0]) cap_token_save(b->s->out.name, restore);
        if (!have_node) { fail(b, PLH_E_NOENT, "the portal returned no stream"); return 0; }
        /* Hyprland/wlr/GNOME portals may omit position/size in streams metadata: fall back to s->out */
        uint32_t eff_w = (have_size && stream_w > 0) ? (uint32_t)stream_w : b->s->out.width;
        uint32_t eff_h = (have_size && stream_h > 0) ? (uint32_t)stream_h : b->s->out.height;
        int32_t eff_x = have_pos ? stream_x : b->s->out.x;
        int32_t eff_y = have_pos ? stream_y : b->s->out.y;
        if (!b->s->width) b->s->width = eff_w;
        if (!b->s->height) b->s->height = eff_h;
        PLH_INFO(MOD, "stream %u: portal stream node=%u %ux%u%s at %d,%d%s (cursor_mode=%u)",
                 b->s->id, node, eff_w, eff_h, have_size ? "" : " (fallback s->out)",
                 eff_x, eff_y, have_pos ? "" : " (fallback s->out)", b->cursor_mode);
        b->step = ST_OPEN_PW;
        do_open_pw(b, node);
        break;
    }
    default: break;
    }
    bus_rearm();
    return 0;
}

static int portal_start(struct cap_stream *s, const struct plh_cap_output *out)
{
    int r = bus_get();
    if (r) return r;
    struct portal_be *b = calloc(1, sizeof *b);
    if (!b) return PLH_E_NOMEM;
    b->s = s;
    b->cursor_mode = (s->flags & PLH_CAP_F_CURSOR_EMBEDDED) ? 2u : 4u;
    b->pwfd = -1;
    b->next = pstreams;
    pstreams = b;
    s->be_data = b;
    do_create(b);
    if (b->dead) {
        struct portal_be **pp;
        for (pp = &pstreams; *pp; pp = &(*pp)->next)
            if (*pp == b) { *pp = b->next; break; }
        b->call_slot = sd_bus_slot_unref(b->call_slot);
        b->resp = sd_bus_slot_unref(b->resp);
        free(b);
        s->be_data = NULL;
        return PLH_E_IO;
    }
    bus_rearm();
    PLH_INFO(MOD, "stream %u: ScreenCast session requested for %s (approval may be pending)", s->id, out->name);
    return PLH_E_AGAIN;
}

static void portal_stop(struct cap_stream *s)
{
    struct portal_be *b = s->be_data;
    if (!b) return;
    b->dead = 1;
    struct portal_be **pp;
    for (pp = &pstreams; *pp; pp = &(*pp)->next)
        if (*pp == b) { *pp = b->next; break; }
    cap_pw_stop(b->pw);
    b->call_slot = sd_bus_slot_unref(b->call_slot);
    b->resp = sd_bus_slot_unref(b->resp);
    if (b->session[0] && bus)
        sd_bus_call_method_async(bus, NULL, PD, b->session, "org.freedesktop.portal.Session", "Close", NULL, NULL, "");
    if (b->pwfd >= 0) close(b->pwfd);
    if (bus) { bus_rearm(); sd_bus_flush(bus); }
    free(b);
    s->be_data = NULL;
}

const struct cap_backend_ops cap_backend_portal = { "portal", PLH_CAP_BACKEND_PORTAL, portal_start, portal_stop };
