/* outputs_wl.c — enumerates compositor outputs (wl_output v1-4 + xdg_output) with a persistent
 * non-blocking Wayland watcher on the bridge epoll loop, plus one-shot fallback. Owner: capture. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <wayland-client.h>
#include "xdg-output-unstable-v1-client-protocol.h"
#include "cap_internal.h"

#define MOD "outputs-wl"
#define RECONNECT_NS 2000000000ull /* 2 s */

struct wl_watch;

struct wo {
    int used;
    uint32_t global;
    struct wl_output *wl;
    uint32_t ver;
    struct zxdg_output_v1 *xdg;
    struct wl_watch *watch; /* NULL in one-shot mode */
    int have_logical;
    int have_logical_size;
    int32_t lx, ly;
    int32_t lw, lh;
    uint32_t mode_w, mode_h;
    uint32_t refresh_mhz;
    int32_t gx, gy;
    int32_t transform;
    int32_t scale;
    char name[PLH_NAME_MAX];
    char desc[PLH_NAME_MAX];
    char make_model[PLH_NAME_MAX];
};

struct ctx {
    struct wl_registry *reg;
    struct zxdg_output_manager_v1 *xm;
    struct wo outs[CAP_MAX_OUTPUTS];
    int n;
    int has_kwin_screencast;
};

struct wl_watch {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct zxdg_output_manager_v1 *xm;
    struct wo outs[CAP_MAX_OUTPUTS];
    struct plh_cap_output cached[CAP_MAX_OUTPUTS];
    int ncached;
    int active;
    int dirty;
    int has_kwin_screencast;
    int reconnect_tfd;
    void (*on_change)(void);
};

static struct wl_watch watcher = { .reconnect_tfd = -1 };
static int kwin_screencast_seen;

int cap_wl_has_kwin_screencast(void)
{
    return watcher.active ? watcher.has_kwin_screencast : kwin_screencast_seen;
}

int cap_output_is_virtual_name(const char *name)
{
    if (!name || !name[0]) return 0;
    if (!strcmp(name, PLH_VOUT_NAME)) return 1;
    if (!strcmp(name, CAP_VOUT_CONNECTOR)) return 1;
    if (!strncmp(name, "Virtual-plh-", 12)) return 1;
    if (!strncmp(name, "HEADLESS-", 9)) return 1;
    return 0;
}

/* stable ids per connector name during the daemon lifetime */
static char known[CAP_MAX_OUTPUTS * 4][PLH_NAME_MAX];
static int nknown;
uint32_t cap_stable_id(const char *name)
{
    for (int i = 0; i < nknown; i++) if (!strcmp(known[i], name)) return (uint32_t)i + 1;
    if (nknown < (int)(sizeof known / sizeof known[0])) {
        snprintf(known[nknown], PLH_NAME_MAX, "%s", name);
        return (uint32_t)++nknown;
    }
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h | 0x80000000u; /* always non-zero and disjoint from 1..64 */
}

static void o_geometry(void *d, struct wl_output *w, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
                       const char *make, const char *model, int32_t transform)
{
    (void)w; (void)pw; (void)ph; (void)sub;
    struct wo *o = d;
    o->gx = x; o->gy = y; o->transform = transform;
    snprintf(o->make_model, PLH_NAME_MAX, "%s %s", make ? make : "", model ? model : "");
    if (o->watch && o->ver < WL_OUTPUT_DONE_SINCE_VERSION) o->watch->dirty = 1;
}
static void o_mode(void *d, struct wl_output *w, uint32_t flags, int32_t width, int32_t height, int32_t refresh)
{
    (void)w;
    struct wo *o = d;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        o->mode_w = (uint32_t)width; o->mode_h = (uint32_t)height;
        o->refresh_mhz = (uint32_t)refresh;
        if (o->watch && o->ver < WL_OUTPUT_DONE_SINCE_VERSION) o->watch->dirty = 1;
    }
}
static void o_done(void *d, struct wl_output *w)
{
    (void)w;
    struct wo *o = d;
    if (o->watch) o->watch->dirty = 1;
}
static void o_scale(void *d, struct wl_output *w, int32_t f) { (void)w; ((struct wo *)d)->scale = f; }
static void o_name(void *d, struct wl_output *w, const char *name)
{
    (void)w;
    snprintf(((struct wo *)d)->name, PLH_NAME_MAX, "%s", name ? name : "");
}
static void o_desc(void *d, struct wl_output *w, const char *desc)
{
    (void)w;
    snprintf(((struct wo *)d)->desc, PLH_NAME_MAX, "%s", desc ? desc : "");
}
static const struct wl_output_listener out_l = { o_geometry, o_mode, o_done, o_scale, o_name, o_desc };

static void x_pos(void *d, struct zxdg_output_v1 *x, int32_t px, int32_t py)
{
    (void)x;
    struct wo *o = d;
    o->lx = px; o->ly = py; o->have_logical = 1;
}
static void x_size(void *d, struct zxdg_output_v1 *x, int32_t w, int32_t h)
{
    (void)x;
    struct wo *o = d;
    if (w > 0 && h > 0) {
        o->lw = w; o->lh = h; o->have_logical_size = 1;
    }
}
static void x_done(void *d, struct zxdg_output_v1 *x)
{
    (void)x;
    struct wo *o = d;
    if (o->watch) o->watch->dirty = 1;
}
static void x_name(void *d, struct zxdg_output_v1 *x, const char *n)
{
    (void)x;
    struct wo *o = d;
    if (!o->name[0] && n) snprintf(o->name, PLH_NAME_MAX, "%s", n);
}
static void x_desc(void *d, struct zxdg_output_v1 *x, const char *n)
{
    (void)x;
    struct wo *o = d;
    if (!o->desc[0] && n) snprintf(o->desc, PLH_NAME_MAX, "%s", n);
}
static const struct zxdg_output_v1_listener xo_l = { x_pos, x_size, x_done, x_name, x_desc };

static int cmp_out(const void *a, const void *b)
{
    const struct plh_cap_output *x = a, *y = b;
    if (x->y != y->y) return x->y < y->y ? -1 : 1;
    return x->x < y->x ? -1 : x->x > y->x;
}

static void build_output(const struct wo *o, int fallback_idx, struct plh_cap_output *dst)
{
    static const uint32_t rot[] = { 0, 90, 180, 270, 0, 90, 180, 270 };
    memset(dst, 0, sizeof *dst);
    dst->rotation = rot[o->transform & 7];
    dst->refresh_mhz = o->refresh_mhz;
    if (o->have_logical) {
        dst->x = o->lx;
        dst->y = o->ly;
    } else {
        dst->x = o->gx;
        dst->y = o->gy;
    }
    uint32_t mw = o->mode_w, mh = o->mode_h;
    if (dst->rotation == 90 || dst->rotation == 270) { uint32_t tmp = mw; mw = mh; mh = tmp; }
    if (o->have_logical_size && o->lw > 0 && o->lh > 0) {
        dst->width = (uint32_t)o->lw;
        dst->height = (uint32_t)o->lh;
        if (mw > 0) dst->scale_x1000 = (uint32_t)(((uint64_t)mw * 1000 + (uint32_t)o->lw / 2) / (uint32_t)o->lw);
        else dst->scale_x1000 = (uint32_t)(o->scale > 0 ? o->scale * 1000 : 1000);
    } else {
        dst->width = mw;
        dst->height = mh;
        dst->scale_x1000 = (uint32_t)(o->scale > 0 ? o->scale * 1000 : 1000);
    }
    if (o->name[0]) snprintf(dst->name, PLH_NAME_MAX, "%s", o->name);
    else snprintf(dst->name, PLH_NAME_MAX, "output-%d", fallback_idx);
    if (o->desc[0]) snprintf(dst->description, PLH_NAME_MAX, "%s", o->desc);
    else if (o->make_model[0]) snprintf(dst->description, PLH_NAME_MAX, "%s", o->make_model);
    dst->output_id = cap_stable_id(dst->name);
    if (dst->x == 0 && dst->y == 0) dst->flags |= PLH_CAP_OUTPUT_PRIMARY;
    if (cap_output_is_virtual_name(dst->name)) dst->flags |= PLH_CAP_OUTPUT_VIRTUAL;
}

static void destroy_wo(struct wo *o)
{
    if (o->xdg) {
        zxdg_output_v1_destroy(o->xdg);
        o->xdg = NULL;
    }
    if (o->wl) {
        if (o->ver >= WL_OUTPUT_RELEASE_SINCE_VERSION) wl_output_release(o->wl);
        else wl_output_destroy(o->wl);
        o->wl = NULL;
    }
    memset(o, 0, sizeof *o);
}

/* ---------------------------------------------------------------- persistent watcher */
static void watch_rebuild_cache(int notify)
{
    struct plh_cap_output next[CAP_MAX_OUTPUTS];
    int nn = 0;
    for (int i = 0; i < CAP_MAX_OUTPUTS && nn < CAP_MAX_OUTPUTS; i++) {
        const struct wo *o = &watcher.outs[i];
        if (!o->used) continue;
        if (o->mode_w == 0 && !o->have_logical_size) continue;
        build_output(o, i, &next[nn]);
        if (next[nn].width > 0 && next[nn].height > 0) nn++;
    }
    if (nn > 1) qsort(next, (size_t)nn, sizeof next[0], cmp_out);
    if (nn > 0) {
        int have_primary = 0;
        for (int i = 0; i < nn; i++)
            if (next[i].flags & PLH_CAP_OUTPUT_PRIMARY) { have_primary = 1; break; }
        if (!have_primary) {
            int first_real = -1;
            for (int i = 0; i < nn; i++)
                if (!(next[i].flags & PLH_CAP_OUTPUT_VIRTUAL)) { first_real = i; break; }
            next[first_real >= 0 ? first_real : 0].flags |= PLH_CAP_OUTPUT_PRIMARY;
        }
    }

    int changed = (nn != watcher.ncached) ||
                  (nn > 0 && memcmp(next, watcher.cached, (size_t)nn * sizeof next[0]) != 0);
    watcher.ncached = nn;
    if (nn > 0) memcpy(watcher.cached, next, (size_t)nn * sizeof next[0]);

    if (changed && notify && watcher.on_change)
        watcher.on_change();
}

static void watch_reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
    struct wl_watch *w = d;
    if (!strcmp(iface, wl_output_interface.name)) {
        struct wo *slot = NULL;
        for (int i = 0; i < CAP_MAX_OUTPUTS; i++) {
            if (!w->outs[i].used) { slot = &w->outs[i]; break; }
        }
        if (!slot) return;
        memset(slot, 0, sizeof *slot);
        slot->used = 1;
        slot->global = name;
        slot->ver = ver < 4 ? ver : 4;
        slot->watch = w;
        slot->wl = wl_registry_bind(r, name, &wl_output_interface, slot->ver);
        if (!slot->wl) { memset(slot, 0, sizeof *slot); return; }
        wl_output_add_listener(slot->wl, &out_l, slot);
        if (w->xm) {
            slot->xdg = zxdg_output_manager_v1_get_xdg_output(w->xm, slot->wl);
            if (slot->xdg) zxdg_output_v1_add_listener(slot->xdg, &xo_l, slot);
        }
    } else if (!strcmp(iface, zxdg_output_manager_v1_interface.name) && !w->xm) {
        w->xm = wl_registry_bind(r, name, &zxdg_output_manager_v1_interface, ver < 3 ? ver : 3);
        if (w->xm) {
            for (int i = 0; i < CAP_MAX_OUTPUTS; i++) {
                struct wo *o = &w->outs[i];
                if (o->used && o->wl && !o->xdg) {
                    o->xdg = zxdg_output_manager_v1_get_xdg_output(w->xm, o->wl);
                    if (o->xdg) zxdg_output_v1_add_listener(o->xdg, &xo_l, o);
                }
            }
        }
    } else if (!strcmp(iface, "zkde_screencast_unstable_v1")) {
        w->has_kwin_screencast = 1;
        kwin_screencast_seen = 1;
    }
}

static void watch_reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
    (void)r;
    struct wl_watch *w = d;
    for (int i = 0; i < CAP_MAX_OUTPUTS; i++) {
        if (w->outs[i].used && w->outs[i].global == name) {
            destroy_wo(&w->outs[i]);
            w->dirty = 1;
            break;
        }
    }
}
static const struct wl_registry_listener watch_reg_l = { watch_reg_global, watch_reg_remove };

static void watch_disconnect(void)
{
    if (watcher.dpy) plh_loop_del_fd(wl_display_get_fd(watcher.dpy));
    for (int i = 0; i < CAP_MAX_OUTPUTS; i++)
        if (watcher.outs[i].used) destroy_wo(&watcher.outs[i]);
    if (watcher.xm) {
        zxdg_output_manager_v1_destroy(watcher.xm);
        watcher.xm = NULL;
    }
    if (watcher.reg) {
        wl_registry_destroy(watcher.reg);
        watcher.reg = NULL;
    }
    if (watcher.dpy) {
        wl_display_disconnect(watcher.dpy);
        watcher.dpy = NULL;
    }
    watcher.active = 0;
    watcher.dirty = 0;
    watcher.has_kwin_screencast = 0;
}

static int watch_connect(int notify);

static void watch_reconnect_cb(void *data)
{
    (void)data;
    if (watcher.active) {
        if (watcher.reconnect_tfd >= 0) {
            plh_timer_del(watcher.reconnect_tfd);
            watcher.reconnect_tfd = -1;
        }
        return;
    }
    if (watch_connect(1) == 0) {
        PLH_INFO(MOD, "reconnected Wayland output watcher (%d outputs)", watcher.ncached);
        if (watcher.reconnect_tfd >= 0) {
            plh_timer_del(watcher.reconnect_tfd);
            watcher.reconnect_tfd = -1;
        }
    }
}

static void watch_arm_reconnect(void)
{
    if (watcher.reconnect_tfd < 0)
        watcher.reconnect_tfd = plh_timer_add(RECONNECT_NS, RECONNECT_NS, watch_reconnect_cb, NULL);
}

static void watch_io(int fd, uint32_t ev, void *data)
{
    (void)fd; (void)data;
    if (ev & (EPOLLERR | EPOLLHUP)) {
        PLH_WARN(MOD, "Wayland output watcher disconnected (epoll 0x%x)", ev);
        watch_disconnect();
        watch_arm_reconnect();
        return;
    }
    if (!watcher.dpy || wl_display_dispatch(watcher.dpy) < 0) {
        PLH_WARN(MOD, "Wayland output watcher dispatch failed; will reconnect");
        watch_disconnect();
        watch_arm_reconnect();
        return;
    }
    if (watcher.dpy) wl_display_flush(watcher.dpy);
    if (watcher.dirty) {
        watcher.dirty = 0;
        watch_rebuild_cache(1);
    }
}

static int watch_connect(int notify)
{
    if (watcher.active) return 0;
    watcher.dpy = wl_display_connect(NULL);
    if (!watcher.dpy) return -1;
    watcher.reg = wl_display_get_registry(watcher.dpy);
    if (!watcher.reg) { watch_disconnect(); return -1; }
    wl_registry_add_listener(watcher.reg, &watch_reg_l, &watcher);
    if (wl_display_roundtrip(watcher.dpy) < 0 ||
        wl_display_roundtrip(watcher.dpy) < 0 ||
        wl_display_roundtrip(watcher.dpy) < 0) {
        watch_disconnect();
        return -1;
    }
    if (plh_loop_add_fd(wl_display_get_fd(watcher.dpy), EPOLLIN, watch_io, NULL) < 0) {
        watch_disconnect();
        return -1;
    }
    wl_display_flush(watcher.dpy);
    watcher.dirty = 0;
    watcher.active = 1;
    watch_rebuild_cache(notify);
    return 0;
}

int cap_outputs_wl_init(void (*on_change)(void))
{
    watcher.on_change = on_change;
    if (watcher.active) return 0;
    if (watch_connect(0) == 0) return 0;
    if (getenv("WAYLAND_DISPLAY")) watch_arm_reconnect();
    return -1;
}

void cap_outputs_wl_fini(void)
{
    if (watcher.reconnect_tfd >= 0) {
        plh_timer_del(watcher.reconnect_tfd);
        watcher.reconnect_tfd = -1;
    }
    watch_disconnect();
    watcher.ncached = 0;
    watcher.on_change = NULL;
}

int plh_cap_get_outputs_cached(struct plh_cap_output *out, int max)
{
    if (!watcher.active) return -1;
    int n = watcher.ncached;
    if (max < 0) max = 0;
    if (n > max) n = max;
    if (out && n > 0) memcpy(out, watcher.cached, (size_t)n * sizeof *out);
    return n;
}

/* ---------------------------------------------------------------- one-shot fallback */
static void oneshot_reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
    struct ctx *c = d;
    if (!strcmp(iface, wl_output_interface.name) && c->n < CAP_MAX_OUTPUTS) {
        struct wo *o = &c->outs[c->n++];
        o->used = 1;
        o->global = name;
        o->ver = ver < 4 ? ver : 4;
        o->wl = wl_registry_bind(r, name, &wl_output_interface, o->ver);
        if (o->wl) wl_output_add_listener(o->wl, &out_l, o);
    } else if (!strcmp(iface, zxdg_output_manager_v1_interface.name) && !c->xm) {
        c->xm = wl_registry_bind(r, name, &zxdg_output_manager_v1_interface, ver < 3 ? ver : 3);
    } else if (!strcmp(iface, "zkde_screencast_unstable_v1")) {
        c->has_kwin_screencast = 1;
        kwin_screencast_seen = 1;
    }
}
static void oneshot_reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener oneshot_reg_l = { oneshot_reg_global, oneshot_reg_remove };

int cap_outputs_query_wl(struct plh_cap_output *out, int max)
{
    if (watcher.active)
        return plh_cap_get_outputs_cached(out, max);

    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) return -1;
    struct ctx c;
    memset(&c, 0, sizeof c);
    int n = -1;
    c.reg = wl_display_get_registry(dpy);
    if (!c.reg) goto cleanup;
    wl_registry_add_listener(c.reg, &oneshot_reg_l, &c);
    if (wl_display_roundtrip(dpy) < 0) goto cleanup;
    if (c.xm) {
        for (int i = 0; i < c.n; i++) {
            if (!c.outs[i].wl) continue;
            c.outs[i].xdg = zxdg_output_manager_v1_get_xdg_output(c.xm, c.outs[i].wl);
            if (c.outs[i].xdg) zxdg_output_v1_add_listener(c.outs[i].xdg, &xo_l, &c.outs[i]);
        }
    }
    if (wl_display_roundtrip(dpy) < 0 || wl_display_roundtrip(dpy) < 0) goto cleanup;

    n = 0;
    for (int i = 0; i < c.n && n < max; i++) {
        if (c.outs[i].mode_w == 0 && !c.outs[i].have_logical_size) continue;
        build_output(&c.outs[i], i, &out[n]);
        if (out[n].width > 0 && out[n].height > 0) n++;
    }

cleanup:
    for (int i = 0; i < c.n; i++) destroy_wo(&c.outs[i]);
    if (c.xm) zxdg_output_manager_v1_destroy(c.xm);
    if (c.reg) wl_registry_destroy(c.reg);
    wl_display_disconnect(dpy);
    if (n > 1) qsort(out, (size_t)n, sizeof *out, cmp_out);
    if (n > 0) {
        int have_primary = 0;
        for (int i = 0; i < n; i++)
            if (out[i].flags & PLH_CAP_OUTPUT_PRIMARY) { have_primary = 1; break; }
        if (!have_primary) {
            int first_real = -1;
            for (int i = 0; i < n; i++)
                if (!(out[i].flags & PLH_CAP_OUTPUT_VIRTUAL)) { first_real = i; break; }
            out[first_real >= 0 ? first_real : 0].flags |= PLH_CAP_OUTPUT_PRIMARY;
        }
    }
    return n;
}
