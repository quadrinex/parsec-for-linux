/* ei.c — libei backend (GNOME/KDE) with RemoteDesktop portal ConnectToEIS support.
 * Acquires an EIS fd from $PLH_EI_FD or via org.freedesktop.portal.RemoteDesktop over sd-bus,
 * or accepts an already-acquired EIS fd via plh_ei_open_fd(). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <libei.h>
#include <systemd/sd-bus.h>
#include "plh_input.h"

#define PORTAL_DEST     "org.freedesktop.portal.Desktop"
#define PORTAL_PATH     "/org/freedesktop/portal/desktop"
#define PORTAL_RD_IFACE "org.freedesktop.portal.RemoteDesktop"
#define PORTAL_REQ_IFACE "org.freedesktop.portal.Request"
#define PORTAL_SESS_IFACE "org.freedesktop.portal.Session"

struct eib {
    plh_input base;
    struct ei *ei;
    struct ei_device *ptr, *abs_, *kbd;
    uint32_t seq;
    int disconnected;
    sd_bus *bus;              /* kept alive so the portal RemoteDesktop session stays open */
    char session_path[256];
};

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000;
}

/* Drain events; keep devices when the server announces them, and start them. */
static void pump(struct eib *b)
{
    ei_dispatch(b->ei);
    struct ei_event *e;
    while ((e = ei_get_event(b->ei))) {
        switch (ei_event_get_type(e)) {
        case EI_EVENT_DISCONNECT:
            b->disconnected = 1;
            break;
        case EI_EVENT_SEAT_ADDED:
            ei_seat_bind_capabilities(ei_event_get_seat(e), EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                      EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL, NULL);
            break;
        case EI_EVENT_DEVICE_ADDED: {
            struct ei_device *d = ei_event_get_device(e);
            if (ei_device_has_capability(d, EI_DEVICE_CAP_POINTER_ABSOLUTE)) {
                ei_device_unref(b->abs_);
                b->abs_ = ei_device_ref(d);
            }
            if (ei_device_has_capability(d, EI_DEVICE_CAP_POINTER)) {
                ei_device_unref(b->ptr);
                b->ptr = ei_device_ref(d);
            }
            if (ei_device_has_capability(d, EI_DEVICE_CAP_KEYBOARD)) {
                ei_device_unref(b->kbd);
                b->kbd = ei_device_ref(d);
            }
            break;
        }
        case EI_EVENT_DEVICE_REMOVED: {
            struct ei_device *d = ei_event_get_device(e);
            if (b->abs_ == d) { ei_device_unref(b->abs_); b->abs_ = NULL; }
            if (b->ptr  == d) { ei_device_unref(b->ptr);  b->ptr  = NULL; }
            if (b->kbd  == d) { ei_device_unref(b->kbd);  b->kbd  = NULL; }
            break;
        }
        case EI_EVENT_DEVICE_RESUMED:
            ei_device_start_emulating(ei_event_get_device(e), ++b->seq);
            break;
        default: break;
        }
        ei_event_unref(e);
    }
}

static int frame(struct eib *b, struct ei_device *d)
{
    if (!d) return -ENODEV;
    if (b->disconnected) return -EPIPE;
    ei_device_frame(d, now_us());
    pump(b);
    return b->disconnected ? -EPIPE : 0;
}

static int e_key(plh_input *in, int code, int down)
{
    struct eib *b = (struct eib *)in;
    pump(b);
    if (!b->kbd) return -ENODEV;
    ei_device_keyboard_key(b->kbd, (uint32_t)code, down != 0);
    return frame(b, b->kbd);
}

static int e_rel(plh_input *in, int dx, int dy)
{
    struct eib *b = (struct eib *)in;
    pump(b);
    if (!b->ptr) return -ENODEV;
    ei_device_pointer_motion(b->ptr, (double)dx, (double)dy);
    return frame(b, b->ptr);
}

static int e_abs(plh_input *in, int x, int y)
{
    struct eib *b = (struct eib *)in;
    pump(b);
    if (!b->abs_) return -ENODEV;
    ei_device_pointer_motion_absolute(b->abs_, (double)x, (double)y);
    return frame(b, b->abs_);
}

static int e_btn(plh_input *in, enum plh_button bt, int down)
{
    static const uint32_t code[] = { 0x110, 0x111, 0x112, 0x113, 0x114 }; /* BTN_LEFT.. */
    struct eib *b = (struct eib *)in;
    pump(b);
    struct ei_device *d = b->abs_ ? b->abs_ : b->ptr;
    if (!d) return -ENODEV;
    ei_device_button_button(d, code[bt], down != 0);
    return frame(b, d);
}

static int e_wheel(plh_input *in, int v, int h)
{
    struct eib *b = (struct eib *)in;
    pump(b);
    struct ei_device *d = b->ptr ? b->ptr : b->abs_;
    if (!d) return -ENODEV;
    int32_t neg_v = (v == INT_MIN) ? INT_MAX : -v;
    ei_device_scroll_discrete(d, h, neg_v);
    return frame(b, d);
}

static void e_close(plh_input *in)
{
    struct eib *b = (struct eib *)in;
    ei_device_unref(b->abs_);
    ei_device_unref(b->ptr);
    ei_device_unref(b->kbd);
    ei_unref(b->ei);
    if (b->bus) {
        if (b->session_path[0]) {
            sd_bus_call_method(b->bus, PORTAL_DEST, b->session_path,
                               PORTAL_SESS_IFACE, "Close", NULL, NULL, "");
        }
        sd_bus_flush_close_unref(b->bus);
    }
    free(b);
}

static const struct plh_input_ops ei_ops = { "libei", e_key, e_rel, e_abs, e_btn, e_wheel, e_close };

int plh_ei_fd(plh_input *in)
{
    if (!in || in->ops != &ei_ops) return -1;
    struct eib *b = (struct eib *)in;
    return b->ei ? ei_get_fd(b->ei) : -1;
}

int plh_ei_dispatch(plh_input *in)
{
    if (!in || in->ops != &ei_ops) return -EINVAL;
    struct eib *b = (struct eib *)in;
    if (!b->ei) return -EINVAL;
    pump(b);
    return b->disconnected ? -EPIPE : 0;
}

plh_input *plh_ei_open_fd(int fd, const plh_rect *desktop, char *err, size_t errlen)
{
    if (fd < 0) {
        if (err && errlen) snprintf(err, errlen, "libei: invalid fd");
        return NULL;
    }
    if (!desktop || desktop->w <= 0 || desktop->h <= 0) {
        if (err && errlen) snprintf(err, errlen, "libei: invalid desktop");
        return NULL;
    }
    struct eib *b = calloc(1, sizeof *b);
    if (!b) { if (err && errlen) snprintf(err, errlen, "calloc"); return NULL; }
    b->base.ops = &ei_ops; b->base.desktop = *desktop;
    b->ei = ei_new_sender(NULL);
    if (!b->ei) {
        if (err && errlen) snprintf(err, errlen, "libei: ei_new_sender failed");
        free(b);
        return NULL;
    }
    ei_configure_name(b->ei, "parsec-for-linux");
    int rc = ei_setup_backend_fd(b->ei, fd);
    if (rc < 0) {
        if (err && errlen) snprintf(err, errlen, "libei: connection refused (%s)", strerror(-rc));
        ei_unref(b->ei);
        free(b);
        return NULL;
    }
    pump(b);
    return &b->base;
}

/* ---- org.freedesktop.portal.RemoteDesktop via sd-bus ---- */

struct portal_wait {
    int done;
    uint32_t response;
    char session_handle[256];
};

static int add_dict_str(sd_bus_message *m, const char *k, const char *v)
{
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", k);
    if (r < 0) return r;
    r = sd_bus_message_append(m, "v", "s", v);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static int add_dict_u32(sd_bus_message *m, const char *k, uint32_t v)
{
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "s", k);
    if (r < 0) return r;
    r = sd_bus_message_append(m, "v", "u", v);
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static int on_portal_response(sd_bus_message *m, void *ud, sd_bus_error *err)
{
    (void)err;
    struct portal_wait *w = ud;
    if (sd_bus_message_read(m, "u", &w->response) < 0) {
        w->response = 2;
        w->done = 1;
        return 0;
    }
    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key = NULL;
            if (sd_bus_message_read(m, "s", &key) > 0 && key && !strcmp(key, "session_handle")) {
                char type = 0;
                const char *contents = NULL;
                if (sd_bus_message_peek_type(m, &type, &contents) > 0 && contents && !strcmp(contents, "s")) {
                    if (sd_bus_message_enter_container(m, 'v', "s") >= 0) {
                        const char *sh = NULL;
                        if (sd_bus_message_read(m, "s", &sh) > 0 && sh)
                            snprintf(w->session_handle, sizeof w->session_handle, "%s", sh);
                        sd_bus_message_exit_container(m);
                    }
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
    w->done = 1;
    return 0;
}

static int portal_wait_resp(sd_bus *bus, struct portal_wait *w, int timeout_ms)
{
    uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ull;
    while (!w->done) {
        int r = sd_bus_process(bus, NULL);
        if (r < 0) return r;
        if (r > 0) continue;
        uint64_t now = now_us();
        if (now >= deadline) return -ETIMEDOUT;
        r = sd_bus_wait(bus, deadline - now);
        if (r < 0 && r != -EINTR) return r;
    }
    return 0;
}

static int make_req_path(sd_bus *bus, const char *token, char *out, size_t outlen)
{
    const char *uniq = NULL;
    int r = sd_bus_get_unique_name(bus, &uniq);
    if (r < 0 || !uniq) return r < 0 ? r : -EINVAL;
    char sender[128];
    size_t j = 0;
    for (size_t i = (*uniq == ':' ? 1 : 0); uniq[i] && j + 1 < sizeof sender; i++)
        sender[j++] = (uniq[i] == '.') ? '_' : uniq[i];
    sender[j] = '\0';
    int n = snprintf(out, outlen, "/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
    return (n < 0 || (size_t)n >= outlen) ? -ENAMETOOLONG : 0;
}

static int portal_request_sync(sd_bus *bus, sd_bus_message *call, const char *req_path,
                               int timeout_ms, struct portal_wait *w, char *err, size_t errlen)
{
    sd_bus_slot *slot = NULL;
    sd_bus_message *reply = NULL;
    sd_bus_error berr = SD_BUS_ERROR_NULL;
    memset(w, 0, sizeof *w);

    int r = sd_bus_match_signal(bus, &slot, PORTAL_DEST, req_path,
                                PORTAL_REQ_IFACE, "Response", on_portal_response, w);
    if (r < 0) {
        if (err && errlen) snprintf(err, errlen, "portal match signal: %s", strerror(-r));
        return r;
    }
    r = sd_bus_call(bus, call, 5000000ull, &berr, &reply);
    if (r < 0) {
        if (err && errlen)
            snprintf(err, errlen, "portal call failed: %s", berr.message ? berr.message : strerror(-r));
        sd_bus_error_free(&berr);
        sd_bus_slot_unref(slot);
        return r;
    }
    /* If portal returned a different Request object path than predicted, re-subscribe. */
    const char *ret_path = NULL;
    if (sd_bus_message_read(reply, "o", &ret_path) > 0 && ret_path && strcmp(ret_path, req_path) != 0) {
        sd_bus_slot_unref(slot);
        slot = NULL;
        r = sd_bus_match_signal(bus, &slot, PORTAL_DEST, ret_path,
                                PORTAL_REQ_IFACE, "Response", on_portal_response, w);
        if (r < 0) {
            if (err && errlen) snprintf(err, errlen, "portal re-match signal: %s", strerror(-r));
            sd_bus_message_unref(reply);
            sd_bus_error_free(&berr);
            return r;
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&berr);

    r = portal_wait_resp(bus, w, timeout_ms);
    sd_bus_slot_unref(slot);
    if (r < 0) {
        if (err && errlen) snprintf(err, errlen, "portal response wait: %s", strerror(-r));
        return r;
    }
    if (w->response != 0) {
        if (err && errlen)
            snprintf(err, errlen, "portal request %s (code %u)",
                     w->response == 1 ? "cancelled by user" : "denied/failed", w->response);
        return -EACCES;
    }
    return 0;
}

static int acquire_eis_fd_portal(sd_bus **bus_out, char session_out[256], char *err, size_t errlen)
{
    static unsigned req_seq;
    sd_bus *bus = NULL;
    sd_bus_message *m = NULL, *reply = NULL;
    sd_bus_error berr = SD_BUS_ERROR_NULL;
    char token[64], stoken[64], req_path[256];
    struct portal_wait w;
    int eis_fd = -1;
    pid_t pid = getpid();

    session_out[0] = '\0';
    int r = sd_bus_open_user(&bus);
    if (r < 0 || !bus) {
        if (err && errlen) snprintf(err, errlen, "sd_bus_open_user: %s", strerror(-r));
        return -1;
    }

    /* 1. CreateSession */
    snprintf(token, sizeof token, "plh_ei_cr_%d_%u", (int)pid, ++req_seq);
    snprintf(stoken, sizeof stoken, "plh_ei_sess_%d_%u", (int)pid, req_seq);
    if ((r = make_req_path(bus, token, req_path, sizeof req_path)) < 0) {
        if (err && errlen) snprintf(err, errlen, "portal path: %s", strerror(-r));
        goto fail;
    }
    r = sd_bus_message_new_method_call(bus, &m, PORTAL_DEST, PORTAL_PATH, PORTAL_RD_IFACE, "CreateSession");
    if (r < 0) goto fail_bus;
    if ((r = sd_bus_message_open_container(m, 'a', "{sv}")) < 0 ||
        (r = add_dict_str(m, "handle_token", token)) < 0 ||
        (r = add_dict_str(m, "session_handle_token", stoken)) < 0 ||
        (r = sd_bus_message_close_container(m)) < 0)
        goto fail_bus;
    r = portal_request_sync(bus, m, req_path, 5000, &w, err, errlen);
    m = sd_bus_message_unref(m);
    if (r < 0) goto fail;
    if (!w.session_handle[0]) {
        if (err && errlen) snprintf(err, errlen, "portal CreateSession returned empty session_handle");
        goto fail;
    }
    snprintf(session_out, 256, "%s", w.session_handle);

    /* 2. SelectDevices (types = 3: 1=KEYBOARD | 2=POINTER) */
    snprintf(token, sizeof token, "plh_ei_sd_%d_%u", (int)pid, ++req_seq);
    if ((r = make_req_path(bus, token, req_path, sizeof req_path)) < 0) goto fail_bus;
    r = sd_bus_message_new_method_call(bus, &m, PORTAL_DEST, PORTAL_PATH, PORTAL_RD_IFACE, "SelectDevices");
    if (r < 0) goto fail_bus;
    if ((r = sd_bus_message_append(m, "o", session_out)) < 0 ||
        (r = sd_bus_message_open_container(m, 'a', "{sv}")) < 0 ||
        (r = add_dict_str(m, "handle_token", token)) < 0 ||
        (r = add_dict_u32(m, "types", 3u)) < 0 ||
        (r = sd_bus_message_close_container(m)) < 0)
        goto fail_bus;
    r = portal_request_sync(bus, m, req_path, 5000, &w, err, errlen);
    m = sd_bus_message_unref(m);
    if (r < 0) goto fail;

    /* 3. Start (may prompt user via desktop portal dialog) */
    snprintf(token, sizeof token, "plh_ei_st_%d_%u", (int)pid, ++req_seq);
    if ((r = make_req_path(bus, token, req_path, sizeof req_path)) < 0) goto fail_bus;
    r = sd_bus_message_new_method_call(bus, &m, PORTAL_DEST, PORTAL_PATH, PORTAL_RD_IFACE, "Start");
    if (r < 0) goto fail_bus;
    if ((r = sd_bus_message_append(m, "os", session_out, "")) < 0 ||
        (r = sd_bus_message_open_container(m, 'a', "{sv}")) < 0 ||
        (r = add_dict_str(m, "handle_token", token)) < 0 ||
        (r = sd_bus_message_close_container(m)) < 0)
        goto fail_bus;
    r = portal_request_sync(bus, m, req_path, 30000, &w, err, errlen);
    m = sd_bus_message_unref(m);
    if (r < 0) goto fail;

    /* 4. ConnectToEIS */
    r = sd_bus_message_new_method_call(bus, &m, PORTAL_DEST, PORTAL_PATH, PORTAL_RD_IFACE, "ConnectToEIS");
    if (r < 0) goto fail_bus;
    if ((r = sd_bus_message_append(m, "o", session_out)) < 0 ||
        (r = sd_bus_message_open_container(m, 'a', "{sv}")) < 0 ||
        (r = sd_bus_message_close_container(m)) < 0)
        goto fail_bus;
    r = sd_bus_call(bus, m, 5000000ull, &berr, &reply);
    m = sd_bus_message_unref(m);
    if (r < 0) {
        if (err && errlen)
            snprintf(err, errlen, "portal ConnectToEIS: %s", berr.message ? berr.message : strerror(-r));
        sd_bus_error_free(&berr);
        goto fail;
    }
    int raw_fd = -1;
    r = sd_bus_message_read(reply, "h", &raw_fd);
    if (r < 0 || raw_fd < 0) {
        if (err && errlen) snprintf(err, errlen, "portal ConnectToEIS returned no fd");
        reply = sd_bus_message_unref(reply);
        sd_bus_error_free(&berr);
        goto fail;
    }
    eis_fd = fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
    if (eis_fd < 0 && err && errlen)
        snprintf(err, errlen, "dup EIS fd: %s", strerror(errno));
    reply = sd_bus_message_unref(reply);
    sd_bus_error_free(&berr);
    if (eis_fd < 0) goto fail;

    *bus_out = bus;
    return eis_fd;

fail_bus:
    if (err && errlen) snprintf(err, errlen, "portal sd-bus error: %s", strerror(-r));
fail:
    if (m) sd_bus_message_unref(m);
    if (reply) sd_bus_message_unref(reply);
    sd_bus_error_free(&berr);
    if (bus) {
        if (session_out[0]) {
            sd_bus_call_method(bus, PORTAL_DEST, session_out,
                               PORTAL_SESS_IFACE, "Close", NULL, NULL, "");
            session_out[0] = '\0';
        }
        sd_bus_flush_close_unref(bus);
    }
    return -1;
}

plh_input *plh_ei_open_portal(const plh_rect *desktop, char *err, size_t errlen)
{
    if (!desktop || desktop->w <= 0 || desktop->h <= 0) {
        if (err && errlen) snprintf(err, errlen, "libei: invalid desktop");
        return NULL;
    }

    /* Fast path: pre-acquired EIS fd passed via PLH_EI_FD environment variable. */
    const char *env_fd = getenv("PLH_EI_FD");
    if (env_fd && *env_fd) {
        char *end = NULL;
        errno = 0;
        long val = strtol(env_fd, &end, 10);
        if (errno != 0 || end == env_fd || *end != '\0' || val < 0 || val > INT_MAX ||
            fcntl((int)val, F_GETFD) < 0) {
            if (err && errlen) snprintf(err, errlen, "libei: invalid PLH_EI_FD='%s'", env_fd);
            return NULL;
        }
        int dup_fd = fcntl((int)val, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) {
            if (err && errlen) snprintf(err, errlen, "libei: dup PLH_EI_FD: %s", strerror(errno));
            return NULL;
        }
        plh_input *in = plh_ei_open_fd(dup_fd, desktop, err, errlen);
        if (!in) close(dup_fd);
        return in;
    }

    sd_bus *bus = NULL;
    char session_path[256] = "";
    int eis_fd = acquire_eis_fd_portal(&bus, session_path, err, errlen);
    if (eis_fd < 0) return NULL;

    plh_input *in = plh_ei_open_fd(eis_fd, desktop, err, errlen);
    if (!in) {
        close(eis_fd);
        if (bus) {
            if (session_path[0])
                sd_bus_call_method(bus, PORTAL_DEST, session_path,
                                   PORTAL_SESS_IFACE, "Close", NULL, NULL, "");
            sd_bus_flush_close_unref(bus);
        }
        return NULL;
    }
    struct eib *b = (struct eib *)in;
    b->bus = bus;
    snprintf(b->session_path, sizeof b->session_path, "%s", session_path);
    return in;
}
