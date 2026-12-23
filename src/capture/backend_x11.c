/* backend_x11.c — X11 capture: XShm (xcb-shm) + RandR 1.5 outputs + XFixes cursor.
 * Owner: capture. Periodic polling at max_fps (or monitor rate). CPU copy. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <xcb/randr.h>
#include <xcb/shm.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include "cap_internal.h"

#define MOD "x11"

static xcb_connection_t *xc;
static xcb_screen_t *scr;

static int open_xcb(xcb_connection_t **out_conn, xcb_screen_t **out_scr)
{
    int sn = 0;
    xcb_connection_t *c = xcb_connect(NULL, &sn);
    if (!c || xcb_connection_has_error(c)) {
        if (c) xcb_disconnect(c);
        return PLH_E_IO;
    }
    const xcb_setup_t *su = xcb_get_setup(c);
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(su);
    for (; it.rem && sn > 0; sn--) xcb_screen_next(&it);
    if (!it.data) {
        xcb_disconnect(c);
        return PLH_E_IO;
    }
    *out_conn = c;
    *out_scr = it.data;
    return 0;
}

static int x_connect(void)
{
    if (xc && !xcb_connection_has_error(xc)) return 0;
    if (xc) { xcb_disconnect(xc); xc = NULL; scr = NULL; }
    return open_xcb(&xc, &scr);
}

static uint32_t query_monitor_refresh_mhz(xcb_connection_t *c, xcb_randr_get_screen_resources_current_reply_t *res,
                                          xcb_randr_monitor_info_t *m)
{
    if (!res) return 60000;
    int nout = xcb_randr_monitor_info_outputs_length(m);
    if (nout <= 0) return 60000;
    xcb_randr_output_t *outs = xcb_randr_monitor_info_outputs(m);
    xcb_randr_get_output_info_reply_t *oi =
        xcb_randr_get_output_info_reply(c, xcb_randr_get_output_info(c, outs[0], res->config_timestamp), NULL);
    if (!oi) return 60000;
    xcb_randr_crtc_t crtc = oi->crtc;
    free(oi);
    if (!crtc) return 60000;
    xcb_randr_get_crtc_info_reply_t *ci =
        xcb_randr_get_crtc_info_reply(c, xcb_randr_get_crtc_info(c, crtc, res->config_timestamp), NULL);
    if (!ci) return 60000;
    xcb_randr_mode_t mode = ci->mode;
    free(ci);
    if (!mode) return 60000;
    int nmodes = xcb_randr_get_screen_resources_current_modes_length(res);
    xcb_randr_mode_info_t *modes = xcb_randr_get_screen_resources_current_modes(res);
    for (int i = 0; i < nmodes; i++) {
        if (modes[i].id != mode) continue;
        uint64_t denom = (uint64_t)modes[i].htotal * modes[i].vtotal;
        if (modes[i].mode_flags & XCB_RANDR_MODE_FLAG_DOUBLE_SCAN) denom *= 2;
        if (modes[i].mode_flags & XCB_RANDR_MODE_FLAG_INTERLACE) denom /= 2;
        if (denom > 0 && modes[i].dot_clock > 0) {
            uint64_t mhz = ((uint64_t)modes[i].dot_clock * 1000ull + denom / 2) / denom;
            if (mhz >= 1000 && mhz <= 1000000) return (uint32_t)mhz;
        }
        break;
    }
    return 60000;
}

int cap_outputs_query_x11(struct plh_cap_output *out, int max)
{
    int rc = x_connect();
    if (rc) return -1;
    int n = 0;
    xcb_randr_get_screen_resources_current_reply_t *res =
        xcb_randr_get_screen_resources_current_reply(xc, xcb_randr_get_screen_resources_current(xc, scr->root), NULL);
    xcb_randr_get_monitors_reply_t *mr =
        xcb_randr_get_monitors_reply(xc, xcb_randr_get_monitors(xc, scr->root, 1), NULL);
    if (mr) {
        xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(mr);
        for (; it.rem && n < max; xcb_randr_monitor_info_next(&it)) {
            xcb_randr_monitor_info_t *m = it.data;
            struct plh_cap_output *o = &out[n++];
            memset(o, 0, sizeof *o);
            o->x = m->x; o->y = m->y; o->width = m->width; o->height = m->height;
            o->refresh_mhz = query_monitor_refresh_mhz(xc, res, m);
            o->scale_x1000 = 1000;
            if (m->primary) o->flags |= PLH_CAP_OUTPUT_PRIMARY;
            xcb_get_atom_name_reply_t *ar = xcb_get_atom_name_reply(xc, xcb_get_atom_name(xc, m->name), NULL);
            if (ar) {
                snprintf(o->name, sizeof o->name, "%.*s", xcb_get_atom_name_name_length(ar), xcb_get_atom_name_name(ar));
                free(ar);
            }
            if (!o->name[0]) snprintf(o->name, sizeof o->name, "monitor-%d", n - 1);
            o->output_id = cap_stable_id(o->name);
        }
        free(mr);
    }
    free(res);
    if (n == 0 && max > 0) { /* no RandR: a single screen = the root */
        struct plh_cap_output *o = &out[n++];
        memset(o, 0, sizeof *o);
        o->width = scr->width_in_pixels; o->height = scr->height_in_pixels;
        o->refresh_mhz = 60000; o->scale_x1000 = 1000; o->flags = PLH_CAP_OUTPUT_PRIMARY;
        snprintf(o->name, sizeof o->name, "X11-screen");
        o->output_id = cap_stable_id(o->name);
    }
    return n;
}

struct x11_be {
    xcb_connection_t *conn;
    xcb_screen_t     *scr;
    int      timer;
    xcb_shm_seg_t seg;
    int      shmid;
    uint8_t *buf;
    size_t   size;
    uint32_t *cur_px;
    uint32_t cur_serial;
    int      cur_sent;
};

static void send_cursor(struct cap_stream *s, struct x11_be *b)
{
    if (!b->conn || xcb_connection_has_error(b->conn)) return;
    xcb_xfixes_get_cursor_image_reply_t *c =
        xcb_xfixes_get_cursor_image_reply(b->conn, xcb_xfixes_get_cursor_image(b->conn), NULL);
    if (!c) return;
    int vis = c->x >= s->out.x && c->x < s->out.x + (int)s->width && c->y >= s->out.y && c->y < s->out.y + (int)s->height;
    int fresh = !b->cur_sent || c->cursor_serial != b->cur_serial;
    uint32_t w = c->width, h = c->height;
    if (w > s->cursor_max) w = s->cursor_max;
    if (h > s->cursor_max) h = s->cursor_max;
    int len = xcb_xfixes_get_cursor_image_cursor_image_length(c);
    int send_shape = 0;
    if (fresh && w > 0 && h > 0 && b->cur_px && len >= 0 && (size_t)len >= (size_t)c->width * c->height) {
        /* XFixes: 32-bit premultiplied ARGB (BGRA8 in little-endian), stride c->width -> un-premultiply */
        const uint32_t *src = xcb_xfixes_get_cursor_image_cursor_image(c);
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = src[(size_t)y * c->width + x];
                uint8_t a = (uint8_t)(v >> 24);
                if (a && a < 255) {
                    uint32_t r = (((v >> 16) & 0xff) * 255u + a / 2) / a; if (r > 255) r = 255;
                    uint32_t g = (((v >> 8)  & 0xff) * 255u + a / 2) / a; if (g > 255) g = 255;
                    uint32_t bl = ((v        & 0xff) * 255u + a / 2) / a; if (bl > 255) bl = 255;
                    v = ((uint32_t)a << 24) | (r << 16) | (g << 8) | bl;
                }
                b->cur_px[(size_t)y * w + x] = v;
            }
        }
        b->cur_serial = c->cursor_serial;
        b->cur_sent = 1;
        send_shape = 1;
    }
    /* x,y = hotspot position relative to the output */
    cap_stream_cursor(s, vis, c->x - s->out.x, c->y - s->out.y, send_shape ? (uint8_t *)b->cur_px : NULL,
                      w, h, w * 4, c->xhot, c->yhot);
    free(c);
}

static void tick(void *d)
{
    struct cap_stream *s = d;
    struct x11_be *b = s->be_data;
    if (!b || !b->conn || xcb_connection_has_error(b->conn)) {
        cap_stream_state(s, PLH_CAP_STATE_ERROR, PLH_E_IO, "X11 connection lost");
        if (b && b->timer >= 0) { plh_timer_del(b->timer); b->timer = -1; }
        return;
    }
    uint32_t slot;
    uint8_t *px = cap_stream_begin_frame(s, &slot);
    if (px) {
        xcb_shm_get_image_reply_t *r = xcb_shm_get_image_reply(
            b->conn, xcb_shm_get_image(b->conn, b->scr->root, (int16_t)s->out.x, (int16_t)s->out.y, (uint16_t)s->width,
                                       (uint16_t)s->height, ~0u, XCB_IMAGE_FORMAT_Z_PIXMAP, b->seg, 0), NULL);
        if (!r) {
            cap_stream_drop_frame(s);
            cap_stream_state(s, PLH_CAP_STATE_ERROR, PLH_E_IO, "XShmGetImage failed");
            plh_timer_del(b->timer); b->timer = -1;
            return;
        }
        free(r);
        for (uint32_t y = 0; y < s->height; y++) {
            const uint32_t *src = (const uint32_t *)(b->buf + (size_t)y * s->width * 4);
            uint32_t *dst = (uint32_t *)(px + (size_t)y * s->stride);
            for (uint32_t x = 0; x < s->width; x++) dst[x] = src[x] | 0xff000000u;
        }
        cap_stream_commit_frame(s, slot, plh_now_ns(), 0);
    }
    send_cursor(s, b);
}

static int x11_start(struct cap_stream *s, const struct plh_cap_output *out)
{
    (void)out;
    xcb_connection_t *conn = NULL;
    xcb_screen_t *sscr = NULL;
    int rc = open_xcb(&conn, &sscr);
    if (rc) return rc;
    if (sscr->root_depth != 24 && sscr->root_depth != 32) { xcb_disconnect(conn); return PLH_E_UNKNOWN; }
    xcb_shm_query_version_reply_t *v = xcb_shm_query_version_reply(conn, xcb_shm_query_version(conn), NULL);
    if (!v) { xcb_disconnect(conn); return PLH_E_UNKNOWN; }
    free(v);
    xcb_xfixes_query_version_reply_t *xv = xcb_xfixes_query_version_reply(conn, xcb_xfixes_query_version(conn, 4, 0), NULL);
    if (!xv) { xcb_disconnect(conn); return PLH_E_UNKNOWN; }
    free(xv);
    struct x11_be *b = calloc(1, sizeof *b);
    if (!b) { xcb_disconnect(conn); return PLH_E_NOMEM; }
    b->conn = conn;
    b->scr = sscr;
    b->timer = -1;
    b->cur_px = malloc((size_t)s->cursor_max * s->cursor_max * 4);
    if (!b->cur_px) { xcb_disconnect(conn); free(b); return PLH_E_NOMEM; }
    b->size = (size_t)s->width * s->height * 4;
    b->shmid = shmget(IPC_PRIVATE, b->size, IPC_CREAT | 0600);
    if (b->shmid < 0) { free(b->cur_px); xcb_disconnect(conn); free(b); return PLH_E_NOMEM; }
    b->buf = shmat(b->shmid, NULL, 0);
    if (b->buf == (void *)-1) { shmctl(b->shmid, IPC_RMID, NULL); free(b->cur_px); xcb_disconnect(conn); free(b); return PLH_E_NOMEM; }
    b->seg = xcb_generate_id(conn);
    xcb_void_cookie_t ck = xcb_shm_attach_checked(conn, b->seg, (uint32_t)b->shmid, 0);
    xcb_generic_error_t *e = xcb_request_check(conn, ck);
    shmctl(b->shmid, IPC_RMID, NULL); /* destroyed on last detach */
    if (e) { free(e); shmdt(b->buf); free(b->cur_px); xcb_disconnect(conn); free(b); return PLH_E_UNKNOWN; }
    uint32_t fps = s->max_fps ? s->max_fps : (s->out.refresh_mhz ? (s->out.refresh_mhz + 500) / 1000 : 60);
    if (fps < 1) fps = 1;
    if (fps > 240) fps = 240;
    s->be_data = b;
    b->timer = plh_timer_add(1000000, 1000000000ull / fps, tick, s);
    if (b->timer < 0) {
        xcb_shm_detach(conn, b->seg); xcb_flush(conn); shmdt(b->buf);
        free(b->cur_px); xcb_disconnect(conn); free(b); s->be_data = NULL;
        return PLH_E_IO;
    }
    cap_stream_state(s, PLH_CAP_STATE_STREAMING, 0, "X11 XShm");
    return PLH_OK;
}

static void x11_stop(struct cap_stream *s)
{
    struct x11_be *b = s->be_data;
    if (!b) return;
    if (b->timer >= 0) plh_timer_del(b->timer);
    if (b->conn) {
        if (!xcb_connection_has_error(b->conn)) {
            xcb_shm_detach(b->conn, b->seg);
            xcb_flush(b->conn);
        }
        xcb_disconnect(b->conn);
    }
    if (b->buf) shmdt(b->buf);
    free(b->cur_px);
    free(b);
    s->be_data = NULL;
}

const struct cap_backend_ops cap_backend_x11 = { "x11", PLH_CAP_BACKEND_X11, x11_start, x11_stop };
