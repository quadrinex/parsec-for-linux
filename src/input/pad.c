/* pad.c — virtual Xbox 360 gamepad on uinput (045e:028e), laid out like the kernel xpad driver:
 * sticks ABS_X/Y/RX/RY (-32768..32767, Y inverted: up is negative), triggers ABS_Z/RZ (0..255),
 * D-pad ABS_HAT0X/Y, buttons BTN_A/B/X/Y/TL/TR/SELECT/START/MODE/THUMBL/THUMBR.
 * Input is an XINPUT_GAMEPAD-style state; only changes are emitted. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "plh_input.h"

#define PLH_PAD_MAX_FF 16

struct pad_ff_slot {
    int in_use;
    int playing;
    uint16_t strong_magnitude;
    uint16_t weak_magnitude;
};

struct plh_pad {
    int fd;
    int btn[11], hx, hy, axis[6];
    int init;
    struct pad_ff_slot ff[PLH_PAD_MAX_FF];
    uint8_t cur_large;
    uint8_t cur_small;
};

/* XINPUT_GAMEPAD_* bit -> evdev button, in the order of struct plh_pad.btn */
static const struct { unsigned mask; int code; } btnmap[11] = {
    { 0x1000, BTN_A }, { 0x2000, BTN_B }, { 0x4000, BTN_X }, { 0x8000, BTN_Y },
    { 0x0100, BTN_TL }, { 0x0200, BTN_TR }, { 0x0020, BTN_SELECT }, { 0x0010, BTN_START },
    { 0x0400, BTN_MODE }, { 0x0040, BTN_THUMBL }, { 0x0080, BTN_THUMBR },
};
static const int axcode[6] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ };

static int emit(int fd, int type, int code, int val)
{
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = (unsigned short)type; ev.code = (unsigned short)code; ev.value = val;
    ssize_t n;
    do {
        n = write(fd, &ev, sizeof ev);
    } while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof ev)
        return n < 0 ? -errno : -EIO;
    return 0;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

plh_pad *plh_pad_create(int index, char *err, size_t errlen)
{
    int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { snprintf(err, errlen, "open /dev/uinput: %s", strerror(errno)); return NULL; }
#define IO(req, arg) do { if (ioctl(fd, req, arg) < 0) { snprintf(err, errlen, #req ": %s", strerror(errno)); close(fd); return NULL; } } while (0)
    IO(UI_SET_EVBIT, EV_KEY);
    for (int i = 0; i < 11; i++) IO(UI_SET_KEYBIT, btnmap[i].code);
    IO(UI_SET_EVBIT, EV_ABS);
    for (int i = 0; i < 6; i++) {
        struct uinput_abs_setup a;
        memset(&a, 0, sizeof a);
        IO(UI_SET_ABSBIT, axcode[i]);
        a.code = (unsigned short)axcode[i];
        if (i < 4) { a.absinfo.minimum = -32768; a.absinfo.maximum = 32767; a.absinfo.flat = 128; }
        else { a.absinfo.minimum = 0; a.absinfo.maximum = 255; }
        IO(UI_ABS_SETUP, &a);
    }
    for (int i = 0; i < 2; i++) {
        struct uinput_abs_setup a;
        memset(&a, 0, sizeof a);
        IO(UI_SET_ABSBIT, i ? ABS_HAT0Y : ABS_HAT0X);
        a.code = (unsigned short)(i ? ABS_HAT0Y : ABS_HAT0X); a.absinfo.minimum = -1; a.absinfo.maximum = 1;
        IO(UI_ABS_SETUP, &a);
    }
    IO(UI_SET_EVBIT, EV_FF);
    IO(UI_SET_FFBIT, FF_RUMBLE);
    struct uinput_setup us;
    memset(&us, 0, sizeof us);
    us.id.bustype = BUS_USB; us.id.vendor = 0x045e; us.id.product = 0x028e; us.id.version = 0x0110;
    us.ff_effects_max = PLH_PAD_MAX_FF;
    snprintf(us.name, sizeof us.name, "Microsoft X-Box 360 pad (PLH %d)", index);
    IO(UI_DEV_SETUP, &us);
    IO(UI_DEV_CREATE, 0);
#undef IO
    plh_pad *p = calloc(1, sizeof *p);
    if (!p) { ioctl(fd, UI_DEV_DESTROY); close(fd); snprintf(err, errlen, "calloc"); return NULL; }
    p->fd = fd;
    return p;
}

int plh_pad_fd(const plh_pad *p)
{
    return p ? p->fd : -1;
}

static void pad_compute_rumble(const plh_pad *p, uint8_t *large, uint8_t *small)
{
    uint16_t max_strong = 0, max_weak = 0;
    for (int i = 0; i < PLH_PAD_MAX_FF; i++) {
        if (p->ff[i].in_use && p->ff[i].playing) {
            if (p->ff[i].strong_magnitude > max_strong) max_strong = p->ff[i].strong_magnitude;
            if (p->ff[i].weak_magnitude > max_weak) max_weak = p->ff[i].weak_magnitude;
        }
    }
    *large = (uint8_t)(max_strong >> 8);
    *small = (uint8_t)(max_weak >> 8);
}

int plh_pad_handle_ff(plh_pad *p, uint8_t *large_out, uint8_t *small_out)
{
    if (!p || p->fd < 0) return -EINVAL;
    for (;;) {
        struct input_event ev;
        ssize_t n;
        do {
            n = read(p->fd, &ev, sizeof ev);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -errno;
        }
        if (n == 0) return -EPIPE;
        if (n != (ssize_t)sizeof ev) return -EIO;

        if (ev.type == EV_UINPUT) {
            if (ev.code == UI_FF_UPLOAD) {
                struct uinput_ff_upload up;
                memset(&up, 0, sizeof up);
                up.request_id = (uint32_t)ev.value;
                if (ioctl(p->fd, UI_BEGIN_FF_UPLOAD, &up) < 0)
                    return -errno;
                up.retval = 0;
                if (up.effect.id >= 0 && up.effect.id < PLH_PAD_MAX_FF) {
                    if (up.effect.type == FF_RUMBLE) {
                        struct pad_ff_slot *sl = &p->ff[up.effect.id];
                        sl->in_use = 1;
                        sl->strong_magnitude = up.effect.u.rumble.strong_magnitude;
                        sl->weak_magnitude = up.effect.u.rumble.weak_magnitude;
                    } else {
                        up.retval = -EINVAL;
                    }
                } else {
                    up.retval = -ENOSPC;
                }
                if (ioctl(p->fd, UI_END_FF_UPLOAD, &up) < 0)
                    return -errno;
            } else if (ev.code == UI_FF_ERASE) {
                struct uinput_ff_erase er;
                memset(&er, 0, sizeof er);
                er.request_id = (uint32_t)ev.value;
                if (ioctl(p->fd, UI_BEGIN_FF_ERASE, &er) < 0)
                    return -errno;
                er.retval = 0;
                if (er.effect_id < PLH_PAD_MAX_FF) {
                    p->ff[er.effect_id].in_use = 0;
                    p->ff[er.effect_id].playing = 0;
                    p->ff[er.effect_id].strong_magnitude = 0;
                    p->ff[er.effect_id].weak_magnitude = 0;
                }
                if (ioctl(p->fd, UI_END_FF_ERASE, &er) < 0)
                    return -errno;
            }
        } else if (ev.type == EV_FF) {
            if (ev.code < PLH_PAD_MAX_FF && p->ff[ev.code].in_use) {
                p->ff[ev.code].playing = (ev.value > 0) ? 1 : 0;
            }
        }

        uint8_t nl = 0, ns = 0;
        pad_compute_rumble(p, &nl, &ns);
        if (nl != p->cur_large || ns != p->cur_small) {
            p->cur_large = nl;
            p->cur_small = ns;
            if (large_out) *large_out = nl;
            if (small_out) *small_out = ns;
            return 1;
        }
    }
}

int plh_pad_update(plh_pad *p, unsigned buttons, int lt, int rt, int lx, int ly, int rx, int ry)
{
    if (!p) return -EINVAL;
    int r = 0, ch = 0;
    lx = clampi(lx, -32768, 32767);
    ly = clampi(ly, -32768, 32767);
    rx = clampi(rx, -32768, 32767);
    ry = clampi(ry, -32768, 32767);
    lt = clampi(lt, 0, 255);
    rt = clampi(rt, 0, 255);
    int ax[6] = { lx, -1 - ly, rx, -1 - ry, lt, rt };
    int hx = ((buttons & 0x8) ? 1 : 0) - ((buttons & 0x4) ? 1 : 0);
    int hy = ((buttons & 0x2) ? 1 : 0) - ((buttons & 0x1) ? 1 : 0);
    for (int i = 0; i < 11 && !r; i++) {
        int v = (buttons & btnmap[i].mask) != 0;
        if (v != p->btn[i] || !p->init) {
            r = emit(p->fd, EV_KEY, btnmap[i].code, v);
            if (!r) { p->btn[i] = v; ch = 1; }
        }
    }
    for (int i = 0; i < 6 && !r; i++) {
        if (ax[i] != p->axis[i] || !p->init) {
            r = emit(p->fd, EV_ABS, axcode[i], ax[i]);
            if (!r) { p->axis[i] = ax[i]; ch = 1; }
        }
    }
    if (!r && (hx != p->hx || !p->init)) {
        r = emit(p->fd, EV_ABS, ABS_HAT0X, hx);
        if (!r) { p->hx = hx; ch = 1; }
    }
    if (!r && (hy != p->hy || !p->init)) {
        r = emit(p->fd, EV_ABS, ABS_HAT0Y, hy);
        if (!r) { p->hy = hy; ch = 1; }
    }
    if (!r && ch) r = emit(p->fd, EV_SYN, SYN_REPORT, 0);
    if (!r) p->init = 1;
    return r;
}

void plh_pad_destroy(plh_pad *p)
{
    if (!p) return;
    ioctl(p->fd, UI_DEV_DESTROY);
    close(p->fd);
    free(p);
}
