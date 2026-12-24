/* bridge_input.c — service 0x03 "input" of the plh-bridge daemon.
 * Receives Windows events (plh-input-hook.exe) and replays them on the real desktop through a
 * plh_input backend (uinput or libei/RemoteDesktop portal).
 * Safety: each client has its own state (held keys/buttons), released when it disconnects. */
#define _GNU_SOURCE
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <linux/input-event-codes.h>
#include "plh_bridge.h"
#include "plh_input.h"

_Static_assert((int)PLH_IBTN_LEFT   == (int)PLH_BTN_LEFT,   "IBTN_LEFT");
_Static_assert((int)PLH_IBTN_RIGHT  == (int)PLH_BTN_RIGHT,  "IBTN_RIGHT");
_Static_assert((int)PLH_IBTN_MIDDLE == (int)PLH_BTN_MIDDLE, "IBTN_MIDDLE");
_Static_assert((int)PLH_IBTN_X1     == (int)PLH_BTN_X1,     "IBTN_X1");
_Static_assert((int)PLH_IBTN_X2     == (int)PLH_BTN_X2,     "IBTN_X2");

#define MOD "input"
#define MAX_OUTS 16

static plh_input *in;
static int input_backend = 1;     /* 1 = uinput, 2 = libei */
static int ei_fd = -1;
static struct plh_output outs[MAX_OUTS];
static int nouts;
static plh_rect desk;
static int def_tx, def_ty;        /* default translation (primary KWin output) */
static plh_rect pending_desk;
static struct plh_output pending_outs[MAX_OUTS];
static int pending_nouts;
static int pending_tx, pending_ty;
static int has_pending_layout;
static uint64_t last_oob_refresh_ns;

/* Cached KWin priorities per real connector name, learned once at init() and on real-output hotplug. */
struct prio_entry {
    char name[32];
    int  priority;
};
static struct prio_entry kwin_prio[MAX_OUTS];
static int nkwin_prio;
static unsigned int g_key_ref[KEY_CNT];
static unsigned int g_btn_ref[PLH_BTN_COUNT];
/* Mouse mode for motion coming from the hook (which sends ABS + inferred REL):
 * abs (default), rel (pointer-locked games), auto (switches on host cursor visibility).
 * Configured via PLH_INPUT_MOUSE_MODE=abs|rel|auto. */
enum mouse_mode {
    MOUSE_MODE_ABS  = 0,
    MOUSE_MODE_REL  = 1,
    MOUSE_MODE_AUTO = 2,
};
static enum mouse_mode g_mouse_mode = MOUSE_MODE_ABS;
static int g_cursor_visible = 1;

static int is_rel_mouse_mode(void)
{
    if (g_mouse_mode == MOUSE_MODE_REL) return 1;
    if (g_mouse_mode == MOUSE_MODE_AUTO) return g_cursor_visible == 0;
    return 0;
}

static const char *mouse_mode_name(enum mouse_mode m)
{
    if (m == MOUSE_MODE_REL) return "relative";
    if (m == MOUSE_MODE_AUTO) return "auto";
    return "absolute";
}

void plh_input_notify_cursor_visible(int visible)
{
    int v = visible ? 1 : 0;
    if (v == g_cursor_visible) return;
    g_cursor_visible = v;
    if (g_mouse_mode == MOUSE_MODE_AUTO) {
        PLH_INFO(MOD, "cursor %s -> mouse mode %s",
                 v ? "visible" : "hidden",
                 v ? "absolute" : "relative");
    }
}

#define MAX_REDIR 4

/* Redirect table: Windows rect -> KWin rect. Pushed by the DXGI proxy connection, applied to the events of
 * EVERY input client (the hook is another connection), dropped when the owner connection goes away. */
static struct { struct plh_redir e; const struct plh_client *owner; } gredir[2 * MAX_REDIR];
static int ngredir;

static void redir_drop_owner(const struct plh_client *o)
{
    int k = 0;
    for (int i = 0; i < ngredir; i++) if (gredir[i].owner != o) gredir[k++] = gredir[i];
    if (k != ngredir) PLH_INFO(MOD, "redirect entries of a closed connection dropped (%d -> %d)", ngredir, k);
    ngredir = k;
}

/* First matching entry wins (Windows coordinates in, KWin out). */
static int redir_map(int wx, int wy, int *kx, int *ky)
{
    for (int i = 0; i < ngredir; i++)
        if (plh_redirect_map(&gredir[i].e, 1, wx, wy, kx, ky)) return 1;
    return 0;
}

struct icli;
struct pad_slot_ctx {
    struct icli *owner;
    uint32_t     index;
    int          fd;
};

struct icli {
    struct icli *next;            /* all clients, to shift tx/ty when the KWin origin moves */
    struct plh_client *cli;       /* owning bridge client (for FF events) */
    int tx, ty;                   /* KWin = Windows + T, for this client */
    struct plh_layout_map lmap;   /* per-monitor HiDPI layout mapping */
    unsigned char keys[KEY_CNT / 8 + 1];
    unsigned char btns;
    plh_pad *pads[4];             /* virtual gamepads owned by this client */
    struct pad_slot_ctx pad_ctx[4];
};

static void shift_client_layout(struct icli *c, int old_dx, int old_dy, int new_dx, int new_dy)
{
    int ddx = new_dx - old_dx;
    int ddy = new_dy - old_dy;
    plh_translation_shift(&c->tx, &c->ty, old_dx, old_dy, new_dx, new_dy);
    plh_translation_shift(&c->lmap.tx, &c->lmap.ty, old_dx, old_dy, new_dx, new_dy);
    for (int i = 0; i < c->lmap.nmon; i++) {
        c->lmap.mon[i].to.x += ddx;
        c->lmap.mon[i].to.y += ddy;
    }
}

static int nclients;
static struct icli *clients;
static int refresh_timer = -1;

static int any_btn_held(void)
{
    for (int b = 0; b < PLH_BTN_COUNT; b++)
        if (g_btn_ref[b] > 0) return 1;
    return 0;
}

/* Called after button releases: if uinput completed a deferred resize, sync desk and translations. */
static void sync_deferred_layout(void)
{
    if (!has_pending_layout || !in) return;
    if (!memcmp(&in->desktop, &pending_desk, sizeof pending_desk)) {
        if (pending_nouts > 0) {
            memcpy(outs, pending_outs, (size_t)pending_nouts * sizeof pending_outs[0]);
            nouts = pending_nouts;
        }
        if (pending_tx != def_tx || pending_ty != def_ty) {
            for (struct icli *c = clients; c; c = c->next)
                shift_client_layout(c, def_tx, def_ty, pending_tx, pending_ty);
            PLH_INFO(MOD, "default translation %+d,%+d -> %+d,%+d (deferred layout applied)",
                     def_tx, def_ty, pending_tx, pending_ty);
            def_tx = pending_tx;
            def_ty = pending_ty;
        }
        desk = in->desktop;
        has_pending_layout = 0;
        PLH_INFO(MOD, "deferred uinput resize completed in %ld us; desktop %d,%d %dx%d",
                 plh_uinput_last_resize_us(in), desk.x, desk.y, desk.w, desk.h);
    } else if (!any_btn_held()) {
        has_pending_layout = 0;
    }
}

static void copy_name32(char dst[32], const char *src)
{
    size_t len = strnlen(src, 31);
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void save_real_priorities(const struct plh_output *o, int n)
{
    nkwin_prio = 0;
    for (int i = 0; i < n && nkwin_prio < MAX_OUTS; i++) {
        if (plh_output_is_virtual(o[i].name)) continue;
        copy_name32(kwin_prio[nkwin_prio].name, o[i].name);
        kwin_prio[nkwin_prio].priority = o[i].priority;
        nkwin_prio++;
    }
}

static int lookup_priority(const struct prio_entry *tab, int ntab, const char *name, int *prio_out)
{
    for (int i = 0; i < ntab; i++) {
        if (!strcmp(tab[i].name, name)) {
            *prio_out = tab[i].priority;
            return 1;
        }
    }
    return 0;
}

static int real_outputs_match_prio_cache(const struct plh_output *o, int n)
{
    for (int i = 0; i < n; i++) {
        if (plh_output_is_virtual(o[i].name)) continue;
        int dummy;
        if (!lookup_priority(kwin_prio, nkwin_prio, o[i].name, &dummy))
            return 0;
    }
    for (int j = 0; j < nkwin_prio; j++) {
        int found = 0;
        for (int i = 0; i < n; i++) {
            if (!plh_output_is_virtual(o[i].name) && !strcmp(o[i].name, kwin_prio[j].name)) {
                found = 1;
                break;
            }
        }
        if (!found) return 0;
    }
    return 1;
}

static int outputs_equal(const struct plh_output *a, int na, const struct plh_output *b, int nb)
{
    if (na != nb) return 0;
    for (int i = 0; i < na; i++) {
        if (a[i].x != b[i].x || a[i].y != b[i].y ||
            a[i].w != b[i].w || a[i].h != b[i].h ||
            a[i].priority != b[i].priority ||
            a[i].scale_x1000 != b[i].scale_x1000 ||
            strcmp(a[i].name, b[i].name) != 0)
            return 0;
    }
    return 1;
}

static int convert_cap_outputs(const struct plh_cap_output *co, int nc,
                               struct plh_output *o, int max)
{
    int n = 0;
    for (int i = 0; i < nc && n < max; i++) {
        if (co[i].width == 0 || co[i].height == 0 ||
            co[i].width > (uint32_t)INT_MAX || co[i].height > (uint32_t)INT_MAX)
            continue;
        memset(&o[n], 0, sizeof o[n]);
        copy_name32(o[n].name, co[i].name);
        o[n].x = co[i].x;
        o[n].y = co[i].y;
        o[n].w = (int)co[i].width;
        o[n].h = (int)co[i].height;
        o[n].scale_x1000 = co[i].scale_x1000 ? co[i].scale_x1000 : 1000u;
        int virt = (co[i].flags & PLH_CAP_OUTPUT_VIRTUAL) != 0 || plh_output_is_virtual(o[n].name);
        o[n].priority = virt ? 0 : ((co[i].flags & PLH_CAP_OUTPUT_PRIMARY) ? 1 : 2);
        n++;
    }
    return n;
}

/* Non-blocking output detection backed by capture's persistent Wayland watcher.
 * In steady state (and when Virtual-plh-virtual appears/disappears), returns in <1 us with
 * zero subprocesses while preserving exact KWin priorities learned at init() or on real-output
 * hotplug. Falls back to plh_detect_outputs() only when the Wayland cache is unavailable (<0). */
static int detect_outputs_nonblocking(struct plh_output *o, int max)
{
    if (!o || max <= 0) return 0;
    if (max > MAX_OUTS) max = MAX_OUTS;

    struct plh_cap_output co[MAX_OUTS];
    int nc = plh_cap_get_outputs_cached(co, max);
    if (nc < 0) {
        const char *src;
        int n = plh_detect_outputs(o, max, &src);
        if (n > 0) save_real_priorities(o, n);
        return n;
    }
    if (nc == 0) return 0;

    int n = convert_cap_outputs(co, nc, o, max);
    if (n == 0) return 0;

    if (!real_outputs_match_prio_cache(o, n)) {
        struct plh_output ko[MAX_OUTS];
        const char *src;
        int kn = plh_detect_outputs(ko, MAX_OUTS, &src);
        if (kn > 0) save_real_priorities(ko, kn);
        else nkwin_prio = 0;
        for (int i = 0; i < n; i++) {
            if (plh_output_is_virtual(o[i].name)) continue;
            int prio;
            if (lookup_priority(kwin_prio, nkwin_prio, o[i].name, &prio))
                o[i].priority = prio;
        }
        save_real_priorities(o, n);
        return n;
    }

    for (int i = 0; i < n; i++) {
        if (plh_output_is_virtual(o[i].name)) continue;
        int prio;
        if (lookup_priority(kwin_prio, nkwin_prio, o[i].name, &prio))
            o[i].priority = prio;
    }
    return n;
}

/* Re-read the KWin layout: desktop rect (virtual output included), default translation, uinput
 * range. Called at start, on SET_LAYOUT, periodically while clients exist, and before rejecting
 * a point outside the cached desktop. Returns 1 if active desk or translations changed. */
static int refresh_layout(void)
{
    struct plh_output o[MAX_OUTS];
    int n = detect_outputs_nonblocking(o, MAX_OUTS);
    if (n <= 0) return 0;     /* keep the last known layout */
    if (!has_pending_layout && outputs_equal(o, n, outs, nouts))
        return 0;
    plh_rect d; int tx, ty;
    if (plh_layout_snapshot(o, n, &d, &tx, &ty)) return 0;
    int desk_changed = memcmp(&d, &desk, sizeof d) != 0;
    if (desk_changed && in) {
        if (input_backend == 2) {
            PLH_INFO(MOD, "desktop %d,%d %dx%d -> %d,%d %dx%d (libei)", desk.x, desk.y, desk.w, desk.h, d.x, d.y, d.w, d.h);
            in->desktop = d;
            desk = d;
            has_pending_layout = 0;
        } else {
            int r = plh_uinput_resize(in, &d);
            if (r == 1) {
                pending_desk = d; pending_tx = tx; pending_ty = ty;
                memcpy(pending_outs, o, (size_t)n * sizeof o[0]);
                pending_nouts = n;
                has_pending_layout = 1;
                PLH_INFO(MOD, "uinput resize deferred (button down)");
                return 0;
            }
            if (r < 0) {
                PLH_ERR(MOD, "uinput resize failed: %d", r);
                return 0;
            }
            PLH_INFO(MOD, "desktop %d,%d %dx%d -> %d,%d %dx%d", desk.x, desk.y, desk.w, desk.h, d.x, d.y, d.w, d.h);
            PLH_INFO(MOD, "uinput absolute device recreated in %ld us", plh_uinput_last_resize_us(in));
            desk = d;
            has_pending_layout = 0;
        }
    } else if (desk_changed) {
        desk = d;
        has_pending_layout = 0;
    } else if (has_pending_layout && in && input_backend == 1) {
        plh_uinput_resize(in, &d);
        has_pending_layout = 0;
    }
    memcpy(outs, o, (size_t)n * sizeof o[0]);
    nouts = n;
    int tx_changed = (tx != def_tx || ty != def_ty);
    if (tx_changed) {
        /* KWin moved the primary output: every client's Windows primary stays on the same output,
         * so its translation moves by the same delta. */
        for (struct icli *c = clients; c; c = c->next) shift_client_layout(c, def_tx, def_ty, tx, ty);
        PLH_INFO(MOD, "default translation %+d,%+d -> %+d,%+d (client translations shifted)", def_tx, def_ty, tx, ty);
        def_tx = tx; def_ty = ty;
    }
    return desk_changed || tx_changed;
}

static void refresh_tick(void *data) { (void)data; if (nclients > 0) refresh_layout(); }

static struct icli *cli_state(struct plh_client *c)
{
    struct icli *s = plh_client_get_data(c, PLH_SVC_INPUT);
    if (!s) {
        s = calloc(1, sizeof *s);
        if (!s) return NULL;
        if (nclients == 0) refresh_layout();
        nclients++;
        s->next = clients; clients = s;
        s->cli = c;
        s->tx = def_tx; s->ty = def_ty;
        s->lmap.tx = def_tx; s->lmap.ty = def_ty;
        for (uint32_t i = 0; i < 4; i++) {
            s->pad_ctx[i].owner = s;
            s->pad_ctx[i].index = i;
            s->pad_ctx[i].fd = -1;
        }
        plh_client_set_data(c, PLH_SVC_INPUT, s);
    }
    return s;
}

static void release_keys_all(struct icli *s, int force)
{
    for (int k = 0; k < KEY_CNT; k++) {
        if (!(s->keys[k / 8] & (1u << (k % 8)))) continue;
        if (g_key_ref[k] > 1) {
            s->keys[k / 8] &= (unsigned char)~(1u << (k % 8));
            g_key_ref[k]--;
        } else {
            int r = plh_input_key_evdev(in, k, 0);
            if (r == 0 || force) {
                s->keys[k / 8] &= (unsigned char)~(1u << (k % 8));
                if (g_key_ref[k] > 0) g_key_ref[k]--;
            }
        }
    }
}

static void release_btns_all(struct icli *s, int force)
{
    for (int b = 0; b < PLH_BTN_COUNT; b++) {
        if (!(s->btns & (1u << b))) continue;
        if (g_btn_ref[b] > 1) {
            s->btns &= (unsigned char)~(1u << b);
            g_btn_ref[b]--;
        } else {
            int r = plh_input_button(in, (enum plh_button)b, 0);
            if (r == 0 || force) {
                s->btns &= (unsigned char)~(1u << b);
                if (g_btn_ref[b] > 0) g_btn_ref[b]--;
            }
        }
    }
    sync_deferred_layout();
}

static void release_all(struct icli *s, int force)
{
    release_keys_all(s, force);
    release_btns_all(s, force);
}

static uint32_t g_input_perms = PLH_IPERM_ALL;

static uint32_t plugged_pads_mask(void)
{
    uint32_t mask = 0;
    for (struct icli *s = clients; s; s = s->next) {
        for (uint32_t i = 0; i < 4; i++) {
            if (s->pads[i]) mask |= (1u << i);
        }
    }
    return mask;
}

static void neutral_pad_slot_all(uint32_t idx)
{
    if (idx >= 4) return;
    for (struct icli *s = clients; s; s = s->next) {
        if (s->pads[idx])
            plh_pad_update(s->pads[idx], 0, 0, 0, 0, 0, 0, 0);
    }
}

static int pad_slot_allowed_mask(uint32_t mask, uint32_t idx)
{
    return idx < 4 && ((mask & PLH_IPERM_GAMEPAD) != 0) && ((mask & PLH_IPERM_PAD(idx)) != 0);
}

static int pad_slot_allowed(uint32_t idx)
{
    return pad_slot_allowed_mask(g_input_perms, idx);
}

static void close_pad_slot(struct icli *s, uint32_t idx)
{
    if (idx >= 4) return;
    if (s->pad_ctx[idx].fd >= 0) {
        plh_loop_del_fd(s->pad_ctx[idx].fd);
        s->pad_ctx[idx].fd = -1;
    }
    if (s->pads[idx]) {
        plh_pad_destroy(s->pads[idx]);
        s->pads[idx] = NULL;
    }
}

static void pad_ff_cb(int fd, uint32_t events, void *data)
{
    (void)fd;
    struct pad_slot_ctx *ctx = data;
    struct icli *s = ctx->owner;
    plh_pad *pad = s->pads[ctx->index];
    if (!pad) return;
    if (events & (EPOLLERR | EPOLLHUP)) {
        if (ctx->fd >= 0) {
            plh_loop_del_fd(ctx->fd);
            ctx->fd = -1;
        }
        return;
    }
    uint8_t large = 0, small = 0;
    int r;
    while ((r = plh_pad_handle_ff(pad, &large, &small)) > 0) {
        struct plh_input_gamepad_ff ff = {
            .index = ctx->index,
            .large_motor = large,
            .small_motor = small,
            .led = (uint8_t)(ctx->index & 3u),
            .reserved = 0,
        };
        plh_send_event(s->cli, PLH_MSG_INPUT_GAMEPAD_FF, &ff, sizeof ff);
    }
    if (r < 0) {
        PLH_WARN(MOD, "gamepad %u FF read error: %d", ctx->index, r);
        if (ctx->fd >= 0) {
            plh_loop_del_fd(ctx->fd);
            ctx->fd = -1;
        }
    }
}

static void drop_pads(struct icli *s)
{
    for (uint32_t i = 0; i < 4; i++) close_pad_slot(s, i);
}

static void map_abs_coords(const struct icli *s, int wx, int wy, int64_t *x64, int64_t *y64)
{
    int rx, ry;
    if (redir_map(wx, wy, &rx, &ry)) {
        *x64 = rx;
        *y64 = ry;
    } else if (s->lmap.scaled) {
        plh_layout_map_point(&s->lmap, wx, wy, &rx, &ry);
        *x64 = rx;
        *y64 = ry;
    } else {
        *x64 = (int64_t)wx + (int64_t)s->tx;
        *y64 = (int64_t)wy + (int64_t)s->ty;
    }
}

static int apply(struct icli *s, const struct plh_input_ev *e)
{
    switch (e->type) {
    case PLH_IEV_KEY: {
        if (!(g_input_perms & PLH_IPERM_KEYBOARD)) return 1;
        /* Filter Windows synthetic AltGr LCtrl (VK_LCONTROL/VK_CONTROL with scanCode 0x21D). */
        if ((e->a == 0xA2 || e->a == 0x11) && e->code == 0x21D)
            return 1;
        int code = 0;
        /* VK_PAUSE sends scanCode 0x45 (same as NumLock): check VK_PAUSE before scancode lookup. */
        if (e->a == 0x13) {
            code = KEY_PAUSE;
        } else {
            if (e->code) code = plh_scancode_to_evdev(e->code, e->flags & PLH_IEV_F_EXTENDED);
            if (!code && e->a) code = plh_vk_to_evdev((unsigned)e->a, e->flags & PLH_IEV_F_EXTENDED);
        }
        if (!code || code >= KEY_CNT) return -1;
        int down = e->b != 0;
        int held = (s->keys[code / 8] >> (code % 8)) & 1;
        if (!down) {
            if (!held) return 0;   /* orphan release: ignore (no side effect) */
            if (g_key_ref[code] > 1) {
                s->keys[code / 8] &= (unsigned char)~(1u << (code % 8));
                g_key_ref[code]--;
                return 0;
            }
            int r = plh_input_key_evdev(in, code, 0);
            if (r == 0) {
                s->keys[code / 8] &= (unsigned char)~(1u << (code % 8));
                if (g_key_ref[code] > 0) g_key_ref[code]--;
            }
            return r;
        }
        int r = plh_input_key_evdev(in, code, 1);
        if (r == 0 && !held) {
            s->keys[code / 8] |= (unsigned char)(1u << (code % 8));
            g_key_ref[code]++;
        }
        return r;
    }
    case PLH_IEV_MOVE_REL:
        if (!(g_input_perms & PLH_IPERM_MOUSE)) return 1;
        if ((e->flags & PLH_IEV_F_INFERRED) && !is_rel_mouse_mode()) return 1; /* dropped (absolute mode) */
        return plh_input_move_rel(in, e->a, e->b);
    case PLH_IEV_MOVE_ABS:
        if (!(g_input_perms & PLH_IPERM_MOUSE)) return 1;
        if (is_rel_mouse_mode()) return 1;                                     /* dropped (relative mode) */
        {   /* outside the desktop = invalid message: rejected (never clamped to an edge, see the 0,31 incident) */
            int64_t x64, y64;
            map_abs_coords(s, e->a, e->b, &x64, &y64);
            int64_t dx1 = (int64_t)desk.x + (int64_t)desk.w;
            int64_t dy1 = (int64_t)desk.y + (int64_t)desk.h;
            if (x64 < desk.x || y64 < desk.y || x64 >= dx1 || y64 >= dy1) {
                uint64_t now = plh_now_ns();
                if (last_oob_refresh_ns == 0 || now - last_oob_refresh_ns >= 1000000000ull) {
                    last_oob_refresh_ns = now;
                    if (refresh_layout()) {
                        map_abs_coords(s, e->a, e->b, &x64, &y64);
                        dx1 = (int64_t)desk.x + (int64_t)desk.w;
                        dy1 = (int64_t)desk.y + (int64_t)desk.h;
                    }
                }
            }
            if (x64 < desk.x || y64 < desk.y || x64 >= dx1 || y64 >= dy1) return -1;
            return plh_input_move_abs(in, (int)x64, (int)y64);
        }
    case PLH_IEV_BUTTON: {
        if (!(g_input_perms & PLH_IPERM_MOUSE)) return 1;
        if (e->code >= PLH_BTN_COUNT) return -1;
        int b = e->code;
        int down = e->b != 0;
        int held = (s->btns >> b) & 1;
        if (!down) {
            if (!held) return 0;
            if (g_btn_ref[b] > 1) {
                s->btns &= (unsigned char)~(1u << b);
                g_btn_ref[b]--;
                return 0;
            }
            int r = plh_input_button(in, (enum plh_button)b, 0);
            if (r == 0) {
                s->btns &= (unsigned char)~(1u << b);
                if (g_btn_ref[b] > 0) g_btn_ref[b]--;
                sync_deferred_layout();
            }
            return r;
        }
        int r = plh_input_button(in, (enum plh_button)b, 1);
        if (r == 0 && !held) {
            s->btns |= (unsigned char)(1u << b);
            g_btn_ref[b]++;
        }
        return r;
    }
    case PLH_IEV_WHEEL:
        if (!(g_input_perms & PLH_IPERM_MOUSE)) return 1;
        return plh_input_wheel(in, e->a, e->b);
    }
    return -1;
}

static void handle(struct plh_client *c, const struct plh_msg_hdr *h, const void *p)
{
    if (h->type == PLH_MSG_INPUT_GET_PERMS) {
        struct plh_input_perms r = { g_input_perms, plugged_pads_mask() };
        if (h->seq) plh_reply(c, h, &r, sizeof r);
        return;
    }
    if (h->type == PLH_MSG_INPUT_SET_PERMS) {
        if (!plh_client_is_native(c)) {
            if (h->seq) plh_reply_error(c, h, PLH_E_PERM, "native client required");
            return;
        }
        const struct plh_input_perms *pr = p;
        if (h->size < sizeof *pr) {
            if (h->seq) plh_reply_error(c, h, PLH_E_PROTO, "size");
            return;
        }
        uint32_t old = g_input_perms;
        uint32_t next;
        if (pr->mask & PLH_IPERM_F_PAD_MASK) {
            next = pr->mask & PLH_IPERM_ALL;
        } else {
            uint32_t pads = g_input_perms & PLH_IPERM_PADS_ALL;
            if ((pr->mask & PLH_IPERM_GAMEPAD) && pads == 0)
                pads = PLH_IPERM_PADS_ALL;
            next = (pr->mask & (PLH_IPERM_KEYBOARD | PLH_IPERM_MOUSE | PLH_IPERM_GAMEPAD)) | pads;
        }
        g_input_perms = next;
        if ((old & PLH_IPERM_KEYBOARD) && !(g_input_perms & PLH_IPERM_KEYBOARD)) {
            for (struct icli *cs = clients; cs; cs = cs->next) release_keys_all(cs, 0);
        }
        if ((old & PLH_IPERM_MOUSE) && !(g_input_perms & PLH_IPERM_MOUSE)) {
            for (struct icli *cs = clients; cs; cs = cs->next) release_btns_all(cs, 0);
        }
        for (uint32_t i = 0; i < 4; i++) {
            if (pad_slot_allowed_mask(old, i) && !pad_slot_allowed(i))
                neutral_pad_slot_all(i);
        }
        if (old != g_input_perms) {
            PLH_INFO(MOD, "input perms -> kbd=%u mouse=%u gamepad=%u pads=%u%u%u%u",
                     (g_input_perms & PLH_IPERM_KEYBOARD) ? 1u : 0u,
                     (g_input_perms & PLH_IPERM_MOUSE) ? 1u : 0u,
                     (g_input_perms & PLH_IPERM_GAMEPAD) ? 1u : 0u,
                     (g_input_perms & PLH_IPERM_PAD(0)) ? 1u : 0u,
                     (g_input_perms & PLH_IPERM_PAD(1)) ? 1u : 0u,
                     (g_input_perms & PLH_IPERM_PAD(2)) ? 1u : 0u,
                     (g_input_perms & PLH_IPERM_PAD(3)) ? 1u : 0u);
        }
        struct plh_input_perms r = { g_input_perms, plugged_pads_mask() };
        if (h->seq) plh_reply(c, h, &r, sizeof r);
        return;
    }
    if (h->type == PLH_MSG_INPUT_REDIRECT) {   /* sent by the DXGI proxy, not an injector */
        uint32_t k = plh_client_kind(c);
        if (k != PLH_CLIENT_DXGI &&
            !((k == PLH_CLIENT_TOOL || k == PLH_CLIENT_TEST) && plh_client_is_native(c))) {
            if (h->seq) plh_reply_error(c, h, PLH_E_PERM, "client not allowed to redirect");
            return;
        }
        const struct plh_input_redirect_hdr *rh = p;
        if (h->size < sizeof *rh || rh->count > MAX_REDIR ||
            h->size < sizeof *rh + (uint64_t)rh->count * sizeof(struct plh_redirect)) {
            if (h->seq) plh_reply_error(c, h, PLH_E_PROTO, "size");
            return;
        }
        const struct plh_redirect *pr = (const void *)(rh + 1);
        struct plh_redir parsed[MAX_REDIR];
        int valid = 0;
        for (uint32_t i = 0; i < rh->count; i++) {
            int64_t fw = (int64_t)pr[i].from.right - (int64_t)pr[i].from.left;
            int64_t fh = (int64_t)pr[i].from.bottom - (int64_t)pr[i].from.top;
            int64_t tw = (int64_t)pr[i].to.right - (int64_t)pr[i].to.left;
            int64_t th = (int64_t)pr[i].to.bottom - (int64_t)pr[i].to.top;
            if (fw <= 0 || fh <= 0 || tw <= 0 || th <= 0 ||
                fw > INT_MAX || fh > INT_MAX || tw > INT_MAX || th > INT_MAX)
                continue;   /* degenerate: ignored */
            parsed[valid++] = (struct plh_redir){
                { pr[i].from.left, pr[i].from.top, (int)fw, (int)fh },
                { pr[i].to.left,   pr[i].to.top,   (int)tw, (int)th }
            };
        }
        int other = 0;
        for (int i = 0; i < ngredir; i++) if (gredir[i].owner != c) other++;
        if (other + valid > (int)(sizeof gredir / sizeof *gredir)) {
            if (h->seq) plh_reply_error(c, h, PLH_E_NOMEM, "redirect table full");
            return;
        }
        redir_drop_owner(c);                              /* the new table replaces the owner's old one */
        for (int i = 0; i < valid; i++) {
            gredir[ngredir].e = parsed[i];
            gredir[ngredir].owner = c;
            ngredir++;
        }
        PLH_INFO(MOD, "client %u: %d redirect entries", plh_client_id(c), valid);
        if (h->seq) plh_reply(c, h, NULL, 0);
        return;
    }
    /* Only clients declared "input" (plh-input-hook) or native tools may inject:
     * an adversarial bridge test or another service must never move the real cursor. */
    uint32_t kind = plh_client_kind(c);
    if (kind != PLH_CLIENT_INPUT && !(kind == PLH_CLIENT_TOOL && plh_client_is_native(c))) {
        PLH_WARN(MOD, "client %u (type %u) refused: only INPUT clients inject", plh_client_id(c), kind);
        if (h->seq) plh_reply_error(c, h, PLH_E_PERM, "client not allowed to inject");
        return;
    }
    struct icli *s = cli_state(c);
    if (!s) { if (h->seq) plh_reply_error(c, h, PLH_E_NOMEM, "out of memory"); return; }
    switch (h->type) {
    case PLH_MSG_INPUT_EVENTS: {
        const struct plh_input_events_hdr *eh = p;
        if (h->size < sizeof *eh || eh->count > 4096 ||
            h->size < sizeof *eh + (uint64_t)eh->count * sizeof(struct plh_input_ev)) {
            if (h->seq) plh_reply_error(c, h, PLH_E_PROTO, "size");
            return;
        }
        const struct plh_input_ev *ev = (const void *)(eh + 1);
        struct plh_input_status st = { PLH_OK, 0 };
        for (uint32_t i = 0; i < eh->count; i++) {
            int r = apply(s, &ev[i]);
            if (r == 0) st.applied++;
            else if (r < 0) PLH_DBG(MOD, "event ignored type=%u code=0x%x a=%d b=%d", ev[i].type, ev[i].code, ev[i].a, ev[i].b);
        }
        if (h->seq) plh_reply(c, h, &st, sizeof st);
        return;
    }
    case PLH_MSG_INPUT_SET_LAYOUT: {
        const struct plh_input_layout_hdr *lh = p;
        if (h->size < sizeof *lh || lh->count == 0 || lh->count > 16 ||
            h->size < sizeof *lh + lh->count * sizeof(struct plh_input_monitor)) {
            if (h->seq) plh_reply_error(c, h, PLH_E_PROTO, "size");
            return;
        }
        const struct plh_input_monitor *m = (const void *)(lh + 1);
        plh_rect w[16]; int prim = 0;
        for (uint32_t i = 0; i < lh->count; i++) {
            w[i] = (plh_rect){ m[i].x, m[i].y, m[i].w, m[i].h };
            if (m[i].primary) prim = (int)i;
        }
        refresh_layout();   /* the layout may have changed (screen unplugged, virtual output) */
        struct plh_input_layout_reply r = { PLH_OK, def_tx, def_ty, desk.x, desk.y, desk.w, desk.h, (uint32_t)input_backend };
        struct plh_layout_map lm;
        if (nouts > 0 && plh_layout_match(w, (int)lh->count, prim, outs, nouts, &lm) == 0) {
            s->lmap = lm;
            s->tx = lm.tx; s->ty = lm.ty;
            r.tx = lm.tx; r.ty = lm.ty;
            if (lm.scaled)
                PLH_INFO(MOD, "client %u: Windows->KWin translation %+d,%+d (HiDPI scaled, %d monitors)",
                         plh_client_id(c), r.tx, r.ty, lm.nmon);
            else
                PLH_INFO(MOD, "client %u: Windows->KWin translation %+d,%+d", plh_client_id(c), r.tx, r.ty);
        } else {
            r.status = PLH_E_NOENT;
            memset(&s->lmap, 0, sizeof s->lmap);
            s->lmap.tx = def_tx; s->lmap.ty = def_ty;
            s->tx = def_tx; s->ty = def_ty;
            PLH_WARN(MOD, "client %u: Windows layout incompatible with KWin, default translation %+d,%+d",
                     plh_client_id(c), def_tx, def_ty);
        }
        if (h->seq) plh_reply(c, h, &r, sizeof r);
        return;
    }
    case PLH_MSG_INPUT_GAMEPAD: {
        const struct plh_input_gamepad *g = p;
        if (h->size < sizeof *g || g->index >= 4) { if (h->seq) plh_reply_error(c, h, PLH_E_PROTO, "size"); return; }
        if (!g->connected) { close_pad_slot(s, g->index); }
        else if (!pad_slot_allowed(g->index)) {
            if (s->pads[g->index])
                plh_pad_update(s->pads[g->index], 0, 0, 0, 0, 0, 0, 0);
            if (h->seq) { struct plh_input_status st = { PLH_OK, 0 }; plh_reply(c, h, &st, sizeof st); }
            return;
        } else {
            if (!s->pads[g->index]) {
                char err[128];
                s->pads[g->index] = plh_pad_create((int)g->index, err, sizeof err);
                if (!s->pads[g->index]) { PLH_ERR(MOD, "gamepad %u: %s", g->index, err); if (h->seq) plh_reply_error(c, h, PLH_E_IO, "gamepad"); return; }
                int pfd = plh_pad_fd(s->pads[g->index]);
                if (pfd >= 0) {
                    if (plh_loop_add_fd(pfd, EPOLLIN, pad_ff_cb, &s->pad_ctx[g->index]) == 0)
                        s->pad_ctx[g->index].fd = pfd;
                    else
                        PLH_WARN(MOD, "gamepad %u: failed to watch FF fd %d", g->index, pfd);
                }
                PLH_INFO(MOD, "client %u: virtual gamepad %u plugged", plh_client_id(c), g->index);
            }
            int pr = plh_pad_update(s->pads[g->index], g->buttons, g->left_trigger, g->right_trigger, g->lx, g->ly, g->rx, g->ry);
            if (pr < 0) {
                PLH_ERR(MOD, "gamepad %u update failed: %d", g->index, pr);
                if (h->seq) plh_reply_error(c, h, PLH_E_IO, "gamepad update");
                return;
            }
        }
        if (h->seq) { struct plh_input_status st = { PLH_OK, 1 }; plh_reply(c, h, &st, sizeof st); }
        return;
    }
    case PLH_MSG_INPUT_RELEASE_ALL: {
        release_all(s, 0);
        struct plh_input_status st = { PLH_OK, 0 };
        if (h->seq) plh_reply(c, h, &st, sizeof st);
        return;
    }
    }
    if (h->seq) plh_reply_error(c, h, PLH_E_UNKNOWN, "unknown input message 0x%04x", h->type);
}

static void client_gone(struct plh_client *c)
{
    redir_drop_owner(c);
    struct icli *s = plh_client_get_data(c, PLH_SVC_INPUT);
    if (!s) return;
    release_all(s, 1);
    drop_pads(s);
    for (struct icli **pp = &clients; *pp; pp = &(*pp)->next)
        if (*pp == s) { *pp = s->next; break; }
    free(s);   /* redirect table goes with it */
    plh_client_set_data(c, PLH_SVC_INPUT, NULL);
    if (nclients > 0) nclients--;
}

#ifdef PLH_HAVE_EI
static void ei_fd_cb(int fd, uint32_t events, void *data)
{
    (void)fd; (void)data;
    if (!in || input_backend != 2) return;
    int r = plh_ei_dispatch(in);
    if (r < 0 || (events & (EPOLLHUP | EPOLLERR))) {
        PLH_WARN(MOD, "libei connection closed (%d, events=0x%x)", r, events);
        if (ei_fd >= 0) {
            plh_loop_del_fd(ei_fd);
            ei_fd = -1;
        }
    }
}
#endif

static int init(void)
{
    /* Opt-in: the service exists (and creates devices) only if PLH_INPUT_BACKEND=uinput|ei.
     * Daemons started for capture/encode/adversarial tests therefore never inject. */
    const char *be = getenv("PLH_INPUT_BACKEND");
    if (!be || (strcmp(be, "uinput") && strcmp(be, "ei"))) {
        PLH_INFO(MOD, "disabled (set PLH_INPUT_BACKEND=uinput or PLH_INPUT_BACKEND=ei to enable)");
        return -1;
    }
    const char *mm = getenv("PLH_INPUT_MOUSE_MODE");
    if (mm && !strcmp(mm, "rel")) g_mouse_mode = MOUSE_MODE_REL;
    else if (mm && !strcmp(mm, "auto")) g_mouse_mode = MOUSE_MODE_AUTO;
    else g_mouse_mode = MOUSE_MODE_ABS;
    g_cursor_visible = 1;

    const char *dp = getenv("PLH_INPUT_DEFAULT_PERMS");
    if (dp && *dp && strcmp(dp, "all") != 0) {
        if (!strcmp(dp, "gamepad")) g_input_perms = PLH_IPERM_GAMEPAD | PLH_IPERM_PADS_ALL;
        else if (!strcmp(dp, "mouse+kbd")) g_input_perms = PLH_IPERM_KEYBOARD | PLH_IPERM_MOUSE | PLH_IPERM_PADS_ALL;
        else if (!strcmp(dp, "keyboard")) g_input_perms = PLH_IPERM_KEYBOARD | PLH_IPERM_PADS_ALL;
        else if (!strcmp(dp, "mouse")) g_input_perms = PLH_IPERM_MOUSE | PLH_IPERM_PADS_ALL;
        else if (!strcmp(dp, "none")) g_input_perms = 0;
        else {
            PLH_WARN(MOD, "unknown PLH_INPUT_DEFAULT_PERMS '%s', using all", dp);
            g_input_perms = PLH_IPERM_ALL;
        }
        PLH_INFO(MOD, "initial input perms '%s' (kbd=%u mouse=%u gamepad=%u pads=%u%u%u%u)", dp,
                 (g_input_perms & PLH_IPERM_KEYBOARD) ? 1u : 0u,
                 (g_input_perms & PLH_IPERM_MOUSE) ? 1u : 0u,
                 (g_input_perms & PLH_IPERM_GAMEPAD) ? 1u : 0u,
                 (g_input_perms & PLH_IPERM_PAD(0)) ? 1u : 0u,
                 (g_input_perms & PLH_IPERM_PAD(1)) ? 1u : 0u,
                 (g_input_perms & PLH_IPERM_PAD(2)) ? 1u : 0u,
                 (g_input_perms & PLH_IPERM_PAD(3)) ? 1u : 0u);
    } else {
        g_input_perms = PLH_IPERM_ALL;
    }

    const char *osrc = "none";
    nouts = plh_detect_outputs(outs, MAX_OUTS, &osrc);
    if (nouts > 0) {
        save_real_priorities(outs, nouts);
    } else {
        struct plh_cap_output co[MAX_OUTS];
        int nc = plh_cap_get_outputs_cached(co, MAX_OUTS);
        if (nc > 0) {
            nouts = convert_cap_outputs(co, nc, outs, MAX_OUTS);
            if (nouts > 0) {
                save_real_priorities(outs, nouts);
                osrc = "wayland-cache";
            }
        }
    }
    PLH_INFO(MOD, "screen layout read via %s", osrc);
    if (nouts > 0) {
        plh_layout_snapshot(outs, nouts, &desk, &def_tx, &def_ty);
    } else {
        desk = (plh_rect){ 0, 0, 5760, 1080 };
        PLH_WARN(MOD, "no way to read the screen layout: assuming desktop 0,0 5760x1080");
    }

    char err[256];
    input_backend = 1;
    ei_fd = -1;
    if (!strcmp(be, "ei")) {
#ifdef PLH_HAVE_EI
        in = plh_ei_open_portal(&desk, err, sizeof err);
        if (in) {
            input_backend = 2;
            int efd = plh_ei_fd(in);
            if (efd >= 0) {
                if (plh_loop_add_fd(efd, EPOLLIN, ei_fd_cb, NULL) == 0)
                    ei_fd = efd;
                else
                    PLH_WARN(MOD, "libei: failed to watch EIS fd %d", efd);
            }
            PLH_INFO(MOD, "libei: connected (fd=%d); desktop %d,%d %dx%d; Windows->KWin %+d,%+d; mouse %s",
                     efd, desk.x, desk.y, desk.w, desk.h, def_tx, def_ty, mouse_mode_name(g_mouse_mode));
        } else {
            PLH_WARN(MOD, "libei unavailable (%s); falling back to uinput", err);
        }
#else
        PLH_WARN(MOD, "PLH_INPUT_BACKEND=ei requested but plh-bridge was built without libei; falling back to uinput");
#endif
    }

    if (!in) {
        input_backend = 1;
        in = plh_uinput_open(&desk, err, sizeof err);
        if (!in) { PLH_ERR(MOD, "uinput: %s", err); return -1; }
        char k[16], r[16], a[16];
        if (plh_uinput_evnodes(in, k, r, a) == 0) {
            const char *de = getenv("XDG_CURRENT_DESKTOP");
            int is_kwin = (de && strstr(de, "KDE")) || !strcmp(osrc, "kwin");
            if (is_kwin && plh_kwin_set_flat_accel(r, 3000, err, sizeof err))
                PLH_WARN(MOD, "flat acceleration not set: %s", err);
            PLH_INFO(MOD, "uinput: keyboard %s, mouse %s, absolute %s; desktop %d,%d %dx%d; Windows->KWin %+d,%+d; mouse %s",
                     k, r, a, desk.x, desk.y, desk.w, desk.h, def_tx, def_ty, mouse_mode_name(g_mouse_mode));
        }
    }
    refresh_timer = plh_timer_add(2000000000ull, 2000000000ull, refresh_tick, NULL);
    return 0;
}

static void fini(void)
{
    if (refresh_timer >= 0) plh_timer_del(refresh_timer);
    refresh_timer = -1;
    if (ei_fd >= 0) {
        plh_loop_del_fd(ei_fd);
        ei_fd = -1;
    }
    plh_input_close(in);
    in = NULL;
    input_backend = 1;
    g_cursor_visible = 1;
    memset(g_key_ref, 0, sizeof g_key_ref);
    memset(g_btn_ref, 0, sizeof g_btn_ref);
    has_pending_layout = 0;
    last_oob_refresh_ns = 0;
    nkwin_prio = 0;
    nouts = 0;
    memset(outs, 0, sizeof outs);
}

static const struct plh_service input_service = {
    .name = "input", .id = PLH_SVC_INPUT, .init = init, .fini = fini,
    .handle = handle, .client_gone = client_gone,
};
PLH_SERVICE_REGISTER(input_service)
