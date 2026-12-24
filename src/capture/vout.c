/* vout.c — virtual display: lifecycle of the KWin virtual output and DISPLAY_STATE. Owner: capture.
 * At most one virtual output. Owners (client connections) are counted; the output goes away when the last owner
 * destroys it or disconnects, or when the bridge exits (KWin drops it if the bridge dies: the output belongs to
 * the stream). Settings come from the environment of the bridge and are the single source of truth. */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cap_internal.h"

#define MOD "vout"
#define MAX_OWNERS 16
#define MAX_SUBSCRIBERS 32
#define CREATE_POLL_NS 100000000ull /* 100 ms */
#define CREATE_MAX_POLLS 60         /* 6 s max */

struct vout_waiter {
    struct plh_client *client;
    struct plh_msg_hdr hdr;
};

static struct plh_client *owners[MAX_OWNERS];
static int nowners;
static struct plh_client *subs[MAX_SUBSCRIBERS];
static int nsubs;
static struct plh_vout_create_reply cur; /* valid while cap_kwin_vout_alive() */

/* Async creation state machine (non-blocking timer, never stalls the event loop) */
static int creating;
static int create_tfd = -1;
static int create_polls;
static int create_ok;
static int create_stable;
static struct plh_vout_create_reply create_prev;
static struct vout_waiter waiters[MAX_OWNERS];
static int nwaiters;

/* Keeper: with PLH_VIRTUAL_DISPLAY_AUTO on and no real output at all (screens asleep and gone, e.g. while the
 * session is locked), Wine has no monitor and Parsec drops every client after a few seconds. The bridge then
 * owns a virtual output itself, so Wine lists it and F2 shows it. The lock screen covers it like any output. */
static char keeper_tag;
#define KEEPER ((struct plh_client *)(void *)&keeper_tag)
static int keeper_zero_ticks;
static int keeper_tfd = -1;

static int env_flag(const char *n)
{
    const char *v = getenv(n);
    return v && v[0] && strcmp(v, "0") && strcmp(v, "false") && strcmp(v, "no");
}

/* Proportional clamping to H.264 encoder limits (4096x2304, even sizes only: odd NV12 resets the GPU). */
static void clamp_vout_size(uint32_t *wp, uint32_t *hp)
{
    uint32_t w = *wp, h = *hp;
    if (w > PLH_VOUT_MAX_WIDTH) {
        h = (uint32_t)((uint64_t)h * PLH_VOUT_MAX_WIDTH / w);
        w = PLH_VOUT_MAX_WIDTH;
    }
    if (h > PLH_VOUT_MAX_HEIGHT) {
        w = (uint32_t)((uint64_t)w * PLH_VOUT_MAX_HEIGHT / h);
        h = PLH_VOUT_MAX_HEIGHT;
    }
    *wp = w & ~1u;
    *hp = h & ~1u;
}

static void parse_mode(uint32_t *w, uint32_t *h, uint32_t *r)
{
    uint32_t ww = 1920, hh = 1080, rr = 60;
    int explicit_hz = 0;
    const char *m = getenv("PLH_VIRTUAL_DISPLAY_MODE");
    if (m && m[0]) {
        unsigned a = 0, b = 0, c = 0;
        int n = sscanf(m, "%ux%u@%u", &a, &b, &c);
        if (n >= 2 && a >= 320 && b >= 200 && a <= 8192 && b <= 8192) {
            ww = a; hh = b;
            if (n == 3 && c >= 24 && c <= 240) { rr = c; explicit_hz = 1; }
        } else {
            PLH_WARN(MOD, "bad PLH_VIRTUAL_DISPLAY_MODE '%s', using 1920x1080", m);
        }
    }
    if (!explicit_hz) {
        const char *hz = getenv("PLH_VIRTUAL_DISPLAY_HZ");
        if (hz && hz[0]) {
            unsigned long v = strtoul(hz, NULL, 10);
            if (v >= 24 && v <= 240) rr = (uint32_t)v;
            else PLH_WARN(MOD, "bad PLH_VIRTUAL_DISPLAY_HZ '%s', using %u", hz, rr);
        }
    }
    clamp_vout_size(&ww, &hh);
    *w = ww; *h = hh; *r = rr * 1000;
}

static int find_virtual(struct plh_vout_create_reply *r)
{
    struct plh_cap_output outs[CAP_MAX_OUTPUTS];
    int n = cap_outputs_query(outs, CAP_MAX_OUTPUTS);
    for (int i = 0; i < n; i++)
        if (outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL) {
            r->output_id = outs[i].output_id; r->x = outs[i].x; r->y = outs[i].y;
            r->width = outs[i].width; r->height = outs[i].height; r->refresh_mhz = outs[i].refresh_mhz;
            snprintf(r->name, sizeof r->name, "%s", outs[i].name);
            return 1;
        }
    return 0;
}

static int owner_idx(struct plh_client *c)
{
    for (int i = 0; i < nowners; i++) if (owners[i] == c) return i;
    return -1;
}

static int waiter_has(struct plh_client *c)
{
    for (int i = 0; i < nwaiters; i++) if (waiters[i].client == c) return 1;
    return 0;
}

static void create_cancel_timer(void)
{
    if (create_tfd >= 0) {
        plh_timer_del(create_tfd);
        create_tfd = -1;
    }
    creating = 0;
}

static void fail_waiters(int rc)
{
    struct vout_waiter ws[MAX_OWNERS];
    int nw = nwaiters;
    if (nw > 0) memcpy(ws, waiters, (size_t)nw * sizeof ws[0]);
    nwaiters = 0;
    for (int i = 0; i < nw; i++) {
        if (ws[i].client == KEEPER)
            PLH_WARN(MOD, "keeper: no real output, cannot create the virtual output (%d)", rc);
        else if (ws[i].hdr.seq)
            plh_reply_error(ws[i].client, &ws[i].hdr, rc, "cannot create the virtual output (%d)", rc);
    }
}

static void drop_if_unowned(void)
{
    if (nowners == 0 && !creating && !cap_has_virtual_stream() && cap_kwin_vout_alive()) {
        cap_kwin_vout_stop();
        memset(&cur, 0, sizeof cur);
        PLH_INFO(MOD, "virtual output removed");
        cap_vout_broadcast_state();
    }
}

static void lost(void)
{
    PLH_WARN(MOD, "virtual output lost (KWin closed it)");
    memset(&cur, 0, sizeof cur);
    nowners = 0;
    if (creating) {
        create_cancel_timer();
        fail_waiters(PLH_E_IO);
    }
    cap_vout_broadcast_state();
}

static void finish_create_ok(void)
{
    struct vout_waiter ws[MAX_OWNERS];
    int nw = nwaiters;
    if (nw > 0) memcpy(ws, waiters, (size_t)nw * sizeof ws[0]);
    nwaiters = 0;
    PLH_INFO(MOD, "virtual output created: %s %d,%d %ux%u", cur.name, cur.x, cur.y, cur.width, cur.height);
    for (int i = 0; i < nw; i++) {
        struct plh_client *c = ws[i].client;
        if (owner_idx(c) < 0) {
            if (nowners >= MAX_OWNERS) {
                if (c != KEEPER && ws[i].hdr.seq)
                    plh_reply_error(c, &ws[i].hdr, PLH_E_BUSY, "too many virtual output owners");
                continue;
            }
            owners[nowners++] = c;
        }
        if (c == KEEPER) {
            PLH_INFO(MOD, "keeper: no real output, holding the virtual output %s %d,%d %ux%u",
                     cur.name, cur.x, cur.y, cur.width, cur.height);
        } else if (ws[i].hdr.seq) {
            struct plh_vout_create_reply rep = cur;
            rep.status = PLH_OK;
            plh_reply(c, &ws[i].hdr, &rep, sizeof rep);
        }
    }
    drop_if_unowned();
    cap_vout_broadcast_state();
}

static void create_poll_tick(void *data)
{
    (void)data;
    if (!creating) { create_cancel_timer(); return; }
    if (!cap_kwin_vout_alive()) {
        create_cancel_timer();
        memset(&cur, 0, sizeof cur);
        fail_waiters(PLH_E_IO);
        return;
    }
    struct plh_vout_create_reply now = { 0 };
    if (find_virtual(&now)) {
        create_ok = 1;
        cur = now;
        create_stable = (now.x == create_prev.x && now.y == create_prev.y &&
                         now.width == create_prev.width && now.height == create_prev.height)
                        ? create_stable + 1 : 0;
        create_prev = now;
    }
    create_polls++;
    if (create_stable >= 3 || create_polls >= CREATE_MAX_POLLS) {
        create_cancel_timer();
        if (!create_ok) {
            cap_kwin_vout_stop();
            memset(&cur, 0, sizeof cur);
            fail_waiters(PLH_E_IO);
            return;
        }
        finish_create_ok();
    }
}

static void request_create(struct plh_client *c, const struct plh_msg_hdr *h, const struct plh_vout_create *rq)
{
    if (creating) {
        if (!h && waiter_has(c)) return;
        if (nwaiters >= MAX_OWNERS) {
            if (c != KEEPER && h && h->seq) plh_reply_error(c, h, PLH_E_BUSY, "too many pending virtual output requests");
            return;
        }
        waiters[nwaiters].client = c;
        if (h) waiters[nwaiters].hdr = *h;
        else memset(&waiters[nwaiters].hdr, 0, sizeof waiters[nwaiters].hdr);
        nwaiters++;
        return;
    }
    if (cap_kwin_vout_alive()) {
        find_virtual(&cur); /* refresh the rect */
        if (owner_idx(c) < 0) {
            if (nowners >= MAX_OWNERS) {
                if (c != KEEPER && h && h->seq) plh_reply_error(c, h, PLH_E_BUSY, "too many virtual output owners");
                return;
            }
            owners[nowners++] = c;
        }
        if (c == KEEPER) {
            PLH_INFO(MOD, "keeper: no real output, holding the virtual output %s %d,%d %ux%u",
                     cur.name, cur.x, cur.y, cur.width, cur.height);
        } else if (h && h->seq) {
            struct plh_vout_create_reply rep = cur;
            rep.status = PLH_OK;
            plh_reply(c, h, &rep, sizeof rep);
        }
        return;
    }

    uint32_t w, h_px, r;
    parse_mode(&w, &h_px, &r);
    if (rq->width && rq->height) {
        w = rq->width; h_px = rq->height;
        if (w < 320 || h_px < 200 || w > 16384 || h_px > 16384) {
            if (c != KEEPER && h && h->seq) plh_reply_error(c, h, PLH_E_INVAL, "invalid virtual output size");
            return;
        }
    }
    uint32_t w0 = w, h0 = h_px;
    clamp_vout_size(&w, &h_px);
    if (w < 320 || h_px < 200) {
        if (c != KEEPER && h && h->seq) plh_reply_error(c, h, PLH_E_INVAL, "invalid virtual output size");
        return;
    }
    if (w != w0 || h_px != h0)
        PLH_WARN(MOD, "virtual output size %ux%u adjusted to %ux%u (even, max %ux%u)",
                 w0, h0, w, h_px, PLH_VOUT_MAX_WIDTH, PLH_VOUT_MAX_HEIGHT);
    memset(&cur, 0, sizeof cur);
    int rc = cap_kwin_vout_start(PLH_VOUT_NAME, PLH_VOUT_DESCRIPTION, w, h_px, lost);
    if (rc) {
        if (c == KEEPER) PLH_WARN(MOD, "keeper: no real output, cannot create the virtual output (%d)", rc);
        else if (h && h->seq) plh_reply_error(c, h, rc, "cannot create the virtual output (%d)", rc);
        return;
    }
    /* KWin first shows the output at 0,0 and then moves it right of the others: poll asynchronously until
     * the rect is stable for 3 consecutive 100 ms ticks (or up to 6 s). */
    creating = 1;
    create_polls = 0;
    create_ok = 0;
    create_stable = 0;
    memset(&create_prev, 0, sizeof create_prev);
    nwaiters = 0;
    waiters[0].client = c;
    if (h) waiters[0].hdr = *h;
    else memset(&waiters[0].hdr, 0, sizeof waiters[0].hdr);
    nwaiters = 1;
    create_tfd = plh_timer_add(CREATE_POLL_NS, CREATE_POLL_NS, create_poll_tick, NULL);
    if (create_tfd < 0) {
        creating = 0;
        cap_kwin_vout_stop();
        memset(&cur, 0, sizeof cur);
        fail_waiters(PLH_E_IO);
    }
}

/* real outputs: DPMS from the kernel (readable without privileges), connector name = KWin output name */
static int connector_dpms_on(const char *name)
{
    DIR *d = opendir("/sys/class/drm");
    int res = -1;
    if (!d) return -1;
    struct dirent *e;
    size_t nl = strlen(name);
    while ((e = readdir(d))) {
        const char *dash = strchr(e->d_name, '-');
        if (strncmp(e->d_name, "card", 4) || !dash || strcmp(dash + 1, name) || strlen(dash + 1) != nl) continue;
        char p[300], buf[32] = "";
        snprintf(p, sizeof p, "/sys/class/drm/%s/status", e->d_name);
        FILE *sf = fopen(p, "r");
        if (!sf) continue;
        int connected = fgets(buf, sizeof buf, sf) && !strncmp(buf, "connected", 9);
        fclose(sf);
        if (!connected) continue;
        buf[0] = 0;
        snprintf(p, sizeof p, "/sys/class/drm/%s/dpms", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (fgets(buf, sizeof buf, f)) res = !strncmp(buf, "On", 2);
        fclose(f);
        break;
    }
    closedir(d);
    return res;
}

static void fill_state(struct plh_display_state *s)
{
    memset(s, 0, sizeof *s);
    s->flags = (env_flag("PLH_VIRTUAL_DISPLAY") ? PLH_DS_OFFER : 0) | (env_flag("PLH_VIRTUAL_DISPLAY_AUTO") ? PLH_DS_AUTO : 0);
    int fake = env_flag("PLH_FAKE_SCREENS_OFF");
    if (fake) s->flags |= PLH_DS_FAKE_OFF;
    parse_mode(&s->mode_width, &s->mode_height, &s->mode_refresh_mhz);
    struct plh_cap_output outs[CAP_MAX_OUTPUTS];
    int n = cap_outputs_query(outs, CAP_MAX_OUTPUTS);
    int right_set = 0;
    for (int i = 0; i < n; i++) {
        if (outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL) {
            s->virtual_active = 1; s->virtual_output_id = outs[i].output_id;
            s->vx = outs[i].x; s->vy = outs[i].y; s->vwidth = outs[i].width; s->vheight = outs[i].height;
            continue;
        }
        s->real_total++;
        if (fake || connector_dpms_on(outs[i].name) == 0) s->real_off++;
        else s->real_on++;
        int32_t r = outs[i].x + (int32_t)outs[i].width;
        if (!right_set || r > s->real_right) { s->real_right = r; right_set = 1; }
    }
}

void cap_vout_subscribe(struct plh_client *c)
{
    if (!c) return;
    for (int i = 0; i < nsubs; i++)
        if (subs[i] == c) return;
    if (nsubs < MAX_SUBSCRIBERS)
        subs[nsubs++] = c;
}

void cap_vout_broadcast_state(void)
{
    if (nsubs == 0) return;
    struct plh_display_state s;
    fill_state(&s);
    for (int i = 0; i < nsubs; i++)
        plh_send_event(subs[i], PLH_MSG_DISPLAY_STATE, &s, sizeof s);
}

void cap_vout_on_outputs_changed(void)
{
    cap_vout_broadcast_state();
}

void cap_vout_handle(struct plh_client *c, const struct plh_msg_hdr *h, const void *p)
{
    switch (h->type) {
    case PLH_MSG_VOUT_CREATE: {
        struct plh_vout_create rq = { 0 };
        memcpy(&rq, p, h->size < sizeof rq ? h->size : sizeof rq);
        if (!env_flag("PLH_VIRTUAL_DISPLAY") && !env_flag("PLH_VIRTUAL_DISPLAY_AUTO")) {
            PLH_WARN(MOD, "VOUT_CREATE refused: PLH_VIRTUAL_DISPLAY and PLH_VIRTUAL_DISPLAY_AUTO are both off");
            if (h->seq) plh_reply_error(c, h, PLH_E_PERM, "virtual display disabled (PLH_VIRTUAL_DISPLAY=0)");
            return;
        }
        request_create(c, h, &rq);
        break;
    }
    case PLH_MSG_VOUT_DESTROY: {
        struct plh_vout_ref ref = { 0 };
        memcpy(&ref, p, h->size < sizeof ref ? h->size : sizeof ref);
        int i = owner_idx(c);
        if (i < 0) {
            if (h->seq) plh_reply_error(c, h, PLH_E_NOENT, "not an owner of a virtual output");
            return;
        }
        owners[i] = owners[--nowners];
        drop_if_unowned();
        if (h->seq) plh_reply(c, h, NULL, 0);
        break;
    }
    case PLH_MSG_DISPLAY_STATE: {
        cap_vout_subscribe(c);
        struct plh_display_state s;
        fill_state(&s);
        if (h->seq) plh_reply(c, h, &s, sizeof s);
        break;
    }
    }
}

static void remove_waiter(struct plh_client *c)
{
    int j = 0;
    for (int i = 0; i < nwaiters; i++)
        if (waiters[i].client != c) waiters[j++] = waiters[i];
    nwaiters = j;
    if (creating && nwaiters == 0 && nowners == 0) {
        create_cancel_timer();
        drop_if_unowned();
    }
}

void cap_vout_client_gone(struct plh_client *c)
{
    for (int i = 0; i < nsubs; i++) {
        if (subs[i] == c) {
            subs[i] = subs[--nsubs];
            break;
        }
    }
    remove_waiter(c);
    int i = owner_idx(c);
    if (i < 0) return;
    owners[i] = owners[--nowners];
    PLH_INFO(MOD, "owner client %u gone (%d owners left)", plh_client_id(c), nowners);
    drop_if_unowned();
}

void cap_vout_stream_closed(void)
{
    drop_if_unowned();
}

int cap_vout_auto_enabled(void)
{
    return env_flag("PLH_VIRTUAL_DISPLAY_AUTO");
}

int cap_vout_stream_acquire(void *owner_tag, uint32_t w, uint32_t h)
{
    if (!owner_tag) return PLH_E_INVAL;
    if (!env_flag("PLH_VIRTUAL_DISPLAY_AUTO")) return PLH_E_PERM;
    struct plh_client *tag = (struct plh_client *)owner_tag;
    struct plh_vout_create rq = { w, h, 0, 0 };
    request_create(tag, NULL, &rq);
    if (owner_idx(tag) >= 0 && cap_kwin_vout_alive()) return PLH_OK;
    if (creating && waiter_has(tag)) return PLH_E_AGAIN;
    return PLH_E_IO;
}

void cap_vout_stream_release(void *owner_tag)
{
    if (!owner_tag) return;
    struct plh_client *tag = (struct plh_client *)owner_tag;
    remove_waiter(tag);
    int i = owner_idx(tag);
    if (i >= 0) {
        owners[i] = owners[--nowners];
        drop_if_unowned();
    }
}

static int keeper_owned(void) { return owner_idx(KEEPER) >= 0; }

static void keeper_release(const char *why)
{
    remove_waiter(KEEPER);
    int i = owner_idx(KEEPER);
    if (i < 0) return;
    owners[i] = owners[--nowners];
    PLH_INFO(MOD, "keeper: releasing the virtual output (%s, %d other owners)", why, nowners);
    drop_if_unowned();
}

static void keeper_tick(void *data)
{
    (void)data;
    if (!env_flag("PLH_VIRTUAL_DISPLAY_AUTO")) { keeper_release("PLH_VIRTUAL_DISPLAY_AUTO is off"); keeper_zero_ticks = 0; return; }
    struct plh_cap_output outs[CAP_MAX_OUTPUTS];
    int n = cap_outputs_query(outs, CAP_MAX_OUTPUTS);
    if (n < 0) return;                            /* compositor unreachable: no decision */
    int real = 0;
    for (int i = 0; i < n; i++) if (!(outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL)) real++;
    if (env_flag("PLH_FAKE_NO_OUTPUTS")) real = 0;
    if (real > 0) { keeper_zero_ticks = 0; keeper_release("a real output is back"); return; }
    if (keeper_owned() && !cap_kwin_vout_alive()) {   /* KWin closed it: own a new one */
        int i = owner_idx(KEEPER);
        owners[i] = owners[--nowners];
    }
    if (keeper_owned() || waiter_has(KEEPER) || ++keeper_zero_ticks < 2) return;   /* two ticks in a row: not a hotplug blip */
    struct plh_vout_create rq = { 0 };
    request_create(KEEPER, NULL, &rq);
}

int cap_vout_init(void)
{
    keeper_tfd = plh_timer_add(3000000000ull, 3000000000ull, keeper_tick, NULL);
    if (keeper_tfd < 0) PLH_WARN(MOD, "keeper timer not started");
    return 0;
}

void cap_vout_fini(void)
{
    create_cancel_timer();
    nwaiters = 0;
    if (keeper_tfd >= 0) {
        plh_timer_del(keeper_tfd);
        keeper_tfd = -1;
    }
    nowners = 0;
    nsubs = 0;
    cap_kwin_vout_stop();
}
