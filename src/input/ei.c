/* ei.c — libei backend (GNOME/KDE). UNTESTED: no portal dialog is triggered here.
 * Takes an EIS fd already obtained (RemoteDesktop.ConnectToEIS portal call done by the caller, or $LIBEI_SOCKET).
 * Not built by default: `make ei-check` (compile only). */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <libei.h>
#include "plh_input.h"

struct eib { plh_input base; struct ei *ei; struct ei_device *ptr, *abs_, *kbd; uint32_t seq; };

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000; }

/* Drain events; keep devices when the server announces them, and start them. */
static void pump(struct eib *b)
{
    ei_dispatch(b->ei);
    struct ei_event *e;
    while ((e = ei_get_event(b->ei))) {
        switch (ei_event_get_type(e)) {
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
static int frame(struct eib *b, struct ei_device *d) { if (!d) return -ENODEV; ei_device_frame(d, now_us()); pump(b); return 0; }

static int e_key(plh_input *in, int code, int down)
{ struct eib *b = (struct eib *)in; pump(b); if (!b->kbd) return -ENODEV; ei_device_keyboard_key(b->kbd, (uint32_t)code, down != 0); return frame(b, b->kbd); }
static int e_rel(plh_input *in, int dx, int dy)
{ struct eib *b = (struct eib *)in; pump(b); if (!b->ptr) return -ENODEV; ei_device_pointer_motion(b->ptr, (double)dx, (double)dy); return frame(b, b->ptr); }
static int e_abs(plh_input *in, int x, int y)
{ struct eib *b = (struct eib *)in; pump(b); if (!b->abs_) return -ENODEV; ei_device_pointer_motion_absolute(b->abs_, (double)x, (double)y); return frame(b, b->abs_); }
static int e_btn(plh_input *in, enum plh_button bt, int down)
{
    static const uint32_t code[] = { 0x110, 0x111, 0x112, 0x113, 0x114 };   /* BTN_LEFT.. */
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
    free(b);
}
static const struct plh_input_ops ei_ops = { "libei", e_key, e_rel, e_abs, e_btn, e_wheel, e_close };

plh_input *plh_ei_open_fd(int fd, const plh_rect *desktop, char *err, size_t errlen)
{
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
