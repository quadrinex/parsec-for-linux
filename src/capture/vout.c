/* vout.c — virtual display: lifecycle of the compositor virtual output and DISPLAY_STATE. Owner: capture.
 * At most one virtual output. Owners (client connections) are counted; the output goes away when the last owner
 * destroys it or disconnects, or when the bridge exits. Supports KWin (zkde_screencast_unstable_v1),
 * Hyprland (hyprctl), and Sway/wlroots (swaymsg). Settings come from the environment of the bridge. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "cap_internal.h"

#define MOD "vout"
#define MAX_OWNERS 16
#define MAX_SUBSCRIBERS 32
#define MAX_PENDING_PIDS 16
#define CREATE_POLL_NS 100000000ull /* 100 ms */
#define CREATE_MAX_POLLS 60         /* 6 s max */
#define CLI_WAIT_MS 200             /* short bounded wait for hyprctl / swaymsg */

enum vout_compositor {
    VOUT_COMP_NONE = 0,
    VOUT_COMP_KWIN,
    VOUT_COMP_HYPRLAND,
    VOUT_COMP_SWAY,
};

struct vout_waiter {
    struct plh_client *client;
    struct plh_msg_hdr hdr;
};

static struct plh_client *owners[MAX_OWNERS];
static int nowners;
static struct plh_client *subs[MAX_SUBSCRIBERS];
static int nsubs;
static struct plh_vout_create_reply cur; /* valid while vout_backend_alive() */

/* Multi-compositor state (KWin uses cap_kwin_vout_* untouched; Hyprland/Sway use CLI helpers) */
static enum vout_compositor active_comp = VOUT_COMP_NONE;
static int ext_vout_active;
static char ext_vout_name[PLH_NAME_MAX];
static uint32_t ext_req_w, ext_req_h, ext_req_hz;
static int ext_mode_applied;
static char pre_vout_names[CAP_MAX_OUTPUTS][PLH_NAME_MAX];
static int pre_vout_count;
static pid_t pending_pids[MAX_PENDING_PIDS];
static int npending_pids;
static int keeper_unsupported_logged;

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
    return v && v[0] && strcmp(v, "0") && strcasecmp(v, "false") && strcasecmp(v, "no");
}

static int has_desktop_word(const char *list, const char *w)
{
    if (!list) return 0;
    size_t n = strlen(w);
    for (const char *p = list; (p = strcasestr(p, w)); p += n)
        if ((p == list || p[-1] == ':') && (p[n] == 0 || p[n] == ':')) return 1;
    return 0;
}

static enum vout_compositor detect_compositor(void)
{
    const char *hypr = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (hypr && hypr[0]) return VOUT_COMP_HYPRLAND;
    const char *sway = getenv("SWAYSOCK");
    if (sway && sway[0]) return VOUT_COMP_SWAY;
    const char *de = getenv("XDG_CURRENT_DESKTOP");
    if (env_flag("KDE_FULL_SESSION") || has_desktop_word(de, "KDE") || cap_wl_has_kwin_screencast())
        return VOUT_COMP_KWIN;
    return VOUT_COMP_NONE;
}

static void reap_pending_pids(void)
{
    int j = 0;
    for (int i = 0; i < npending_pids; i++) {
        int st = 0;
        pid_t r = waitpid(pending_pids[i], &st, WNOHANG);
        if (r == 0) pending_pids[j++] = pending_pids[i];
    }
    npending_pids = j;
}

/* Fork+execvp helper with NO shell and a short bounded wait so the bridge event loop never stalls. */
static int spawn_cmd_argv(const char *const argv[], int timeout_ms)
{
    reap_pending_pids();
    pid_t pid = fork();
    if (pid < 0) {
        PLH_ERR(MOD, "fork failed for %s: %s", argv[0], strerror(errno));
        return PLH_E_IO;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }

    int st = 0;
    int waited_ms = 0;
    while (1) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (WIFEXITED(st)) {
                int code = WEXITSTATUS(st);
                if (code == 0) return PLH_OK;
                if (code == 127) {
                    PLH_WARN(MOD, "command '%s' not found", argv[0]);
                    return PLH_E_NOENT;
                }
                PLH_WARN(MOD, "command '%s' exited with status %d", argv[0], code);
                return PLH_E_IO;
            }
            PLH_WARN(MOD, "command '%s' terminated abnormally", argv[0]);
            return PLH_E_IO;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            return PLH_E_IO;
        }
        if (waited_ms >= timeout_ms) break;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000 }; /* 5 ms */
        nanosleep(&ts, NULL);
        waited_ms += 5;
    }

    /* Still running after bounded wait: track pid for non-blocking reap later. */
    if (npending_pids < MAX_PENDING_PIDS)
        pending_pids[npending_pids++] = pid;
    return PLH_OK;
}

static void snapshot_pre_virtuals(void)
{
    struct plh_cap_output outs[CAP_MAX_OUTPUTS];
    int n = cap_outputs_query(outs, CAP_MAX_OUTPUTS);
    pre_vout_count = 0;
    for (int i = 0; i < n && pre_vout_count < CAP_MAX_OUTPUTS; i++) {
        if (outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL)
            snprintf(pre_vout_names[pre_vout_count++], PLH_NAME_MAX, "%s", outs[i].name);
    }
}

static int was_pre_virtual(const char *name)
{
    for (int i = 0; i < pre_vout_count; i++)
        if (!strcmp(pre_vout_names[i], name)) return 1;
    return 0;
}

static int vout_backend_alive(void)
{
    if (active_comp == VOUT_COMP_KWIN) return cap_kwin_vout_alive();
    if (active_comp == VOUT_COMP_HYPRLAND || active_comp == VOUT_COMP_SWAY) return ext_vout_active;
    return cap_kwin_vout_alive();
}

static void vout_backend_stop(void)
{
    if (active_comp == VOUT_COMP_KWIN) {
        cap_kwin_vout_stop();
    } else if (active_comp == VOUT_COMP_HYPRLAND) {
        if (ext_vout_active) {
            const char *target = ext_vout_name[0] ? ext_vout_name : PLH_VOUT_NAME;
            const char *argv[] = { "hyprctl", "output", "remove", target, NULL };
            spawn_cmd_argv(argv, CLI_WAIT_MS);
        }
        ext_vout_active = 0;
        ext_vout_name[0] = '\0';
        ext_mode_applied = 0;
    } else if (active_comp == VOUT_COMP_SWAY) {
        if (ext_vout_active && ext_vout_name[0]) {
            const char *argv[] = { "swaymsg", "output", ext_vout_name, "unplug", NULL };
            spawn_cmd_argv(argv, CLI_WAIT_MS);
        }
        ext_vout_active = 0;
        ext_vout_name[0] = '\0';
        ext_mode_applied = 0;
    } else if (cap_kwin_vout_alive()) {
        cap_kwin_vout_stop();
    }
    active_comp = VOUT_COMP_NONE;
}

static void apply_hyprland_mode(const char *name, uint32_t w, uint32_t h, uint32_t hz)
{
    char mon[128];
    snprintf(mon, sizeof mon, "%s,%ux%u@%u,auto,1", name, w, h, hz);
    const char *argv[] = { "hyprctl", "keyword", "monitor", mon, NULL };
    spawn_cmd_argv(argv, CLI_WAIT_MS);
}

static void apply_sway_mode(const char *name, uint32_t w, uint32_t h, uint32_t hz)
{
    char res[64];
    snprintf(res, sizeof res, "%ux%u@%uHz", w, h, hz);
    const char *argv[] = { "swaymsg", "output", name, "resolution", res, NULL };
    spawn_cmd_argv(argv, CLI_WAIT_MS);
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
    const struct plh_cap_output *pick = NULL;

    if (active_comp == VOUT_COMP_HYPRLAND || active_comp == VOUT_COMP_SWAY) {
        if (ext_vout_name[0]) {
            for (int i = 0; i < n; i++) {
                if (!strcmp(outs[i].name, ext_vout_name)) {
                    pick = &outs[i];
                    break;
                }
            }
        }
        if (!pick && active_comp == VOUT_COMP_HYPRLAND) {
            for (int i = 0; i < n; i++) {
                if (!strcmp(outs[i].name, PLH_VOUT_NAME)) {
                    pick = &outs[i];
                    break;
                }
            }
        }
        if (!pick) {
            /* Prefer newly created HEADLESS-* / virtual output not present before creation */
            for (int i = 0; i < n; i++) {
                if ((outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL) && !was_pre_virtual(outs[i].name)) {
                    pick = &outs[i];
                    break;
                }
            }
        }
        if (!pick && !ext_vout_name[0]) {
            for (int i = 0; i < n; i++) {
                if (outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL) {
                    pick = &outs[i];
                    break;
                }
            }
        }
    } else {
        for (int i = 0; i < n; i++) {
            if (outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL) {
                pick = &outs[i];
                break;
            }
        }
    }

    if (!pick) return 0;
    r->output_id = pick->output_id;
    r->x = pick->x;
    r->y = pick->y;
    r->width = pick->width;
    r->height = pick->height;
    r->refresh_mhz = pick->refresh_mhz;
    snprintf(r->name, sizeof r->name, "%s", pick->name);
    return 1;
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
    if (nowners == 0 && !creating && !cap_has_virtual_stream() && vout_backend_alive()) {
        vout_backend_stop();
        memset(&cur, 0, sizeof cur);
        PLH_INFO(MOD, "virtual output removed");
        cap_vout_broadcast_state();
    }
}

static void lost(void)
{
    PLH_WARN(MOD, "virtual output lost (KWin closed it)");
    active_comp = VOUT_COMP_NONE;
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
    reap_pending_pids();
    if (!creating) { create_cancel_timer(); return; }
    if (!vout_backend_alive()) {
        create_cancel_timer();
        memset(&cur, 0, sizeof cur);
        fail_waiters(PLH_E_IO);
        return;
    }
    struct plh_vout_create_reply now = { 0 };
    if (find_virtual(&now)) {
        if (active_comp == VOUT_COMP_SWAY && !ext_mode_applied) {
            snprintf(ext_vout_name, sizeof ext_vout_name, "%s", now.name);
            apply_sway_mode(ext_vout_name, ext_req_w, ext_req_h, ext_req_hz);
            ext_mode_applied = 1;
            create_ok = 1;
            cur = now;
            create_prev = now;
            create_stable = 0;
            create_polls++;
            return;
        }
        if (active_comp == VOUT_COMP_HYPRLAND && strcmp(now.name, ext_vout_name) != 0) {
            /* Older Hyprland may assign HEADLESS-* instead of plh-virtual: re-apply mode on actual name */
            snprintf(ext_vout_name, sizeof ext_vout_name, "%s", now.name);
            apply_hyprland_mode(ext_vout_name, ext_req_w, ext_req_h, ext_req_hz);
            create_ok = 1;
            cur = now;
            create_prev = now;
            create_stable = 0;
            create_polls++;
            return;
        }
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
            vout_backend_stop();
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
    if (vout_backend_alive()) {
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

    enum vout_compositor comp = detect_compositor();
    if (comp == VOUT_COMP_NONE) {
        if (c == KEEPER) {
            if (!keeper_unsupported_logged++)
                PLH_INFO(MOD, "keeper: virtual display not supported on this compositor");
        } else if (h && h->seq) {
            plh_reply_error(c, h, PLH_E_NOENT, "virtual display not supported on this compositor");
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
    if (rq->refresh_mhz >= 24000 && rq->refresh_mhz <= 240000)
        r = rq->refresh_mhz;
    uint32_t w0 = w, h0 = h_px;
    clamp_vout_size(&w, &h_px);
    if (w < 320 || h_px < 200) {
        if (c != KEEPER && h && h->seq) plh_reply_error(c, h, PLH_E_INVAL, "invalid virtual output size");
        return;
    }
    if (w != w0 || h_px != h0)
        PLH_WARN(MOD, "virtual output size %ux%u adjusted to %ux%u (even, max %ux%u)",
                 w0, h0, w, h_px, PLH_VOUT_MAX_WIDTH, PLH_VOUT_MAX_HEIGHT);
    uint32_t hz = (r + 500) / 1000;
    if (hz < 24) hz = 60;
    if (hz > 240) hz = 240;

    memset(&cur, 0, sizeof cur);
    int rc = PLH_E_IO;
    if (comp == VOUT_COMP_KWIN) {
        rc = cap_kwin_vout_start(PLH_VOUT_NAME, PLH_VOUT_DESCRIPTION, w, h_px, lost);
        if (rc == PLH_OK) active_comp = VOUT_COMP_KWIN;
    } else if (comp == VOUT_COMP_HYPRLAND) {
        snapshot_pre_virtuals();
        const char *argv_create[] = { "hyprctl", "output", "create", "headless", PLH_VOUT_NAME, NULL };
        rc = spawn_cmd_argv(argv_create, CLI_WAIT_MS);
        if (rc == PLH_OK) {
            active_comp = VOUT_COMP_HYPRLAND;
            ext_vout_active = 1;
            snprintf(ext_vout_name, sizeof ext_vout_name, "%s", PLH_VOUT_NAME);
            ext_req_w = w;
            ext_req_h = h_px;
            ext_req_hz = hz;
            ext_mode_applied = 1;
            apply_hyprland_mode(PLH_VOUT_NAME, w, h_px, hz);
        }
    } else if (comp == VOUT_COMP_SWAY) {
        snapshot_pre_virtuals();
        const char *argv_create[] = { "swaymsg", "create_output", NULL };
        rc = spawn_cmd_argv(argv_create, CLI_WAIT_MS);
        if (rc == PLH_OK) {
            active_comp = VOUT_COMP_SWAY;
            ext_vout_active = 1;
            ext_vout_name[0] = '\0';
            ext_req_w = w;
            ext_req_h = h_px;
            ext_req_hz = hz;
            ext_mode_applied = 0;
        }
    }

    if (rc) {
        if (c == KEEPER) PLH_WARN(MOD, "keeper: no real output, cannot create the virtual output (%d)", rc);
        else if (h && h->seq) plh_reply_error(c, h, rc, "cannot create the virtual output (%d)", rc);
        return;
    }
    /* Wait asynchronously until the new virtual output appears and its rect is stable for 3 ticks (or 6 s max). */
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
        vout_backend_stop();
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
    if ((active_comp == VOUT_COMP_HYPRLAND || active_comp == VOUT_COMP_SWAY) &&
        ext_vout_active && !creating && ext_vout_name[0]) {
        struct plh_vout_create_reply tmp = { 0 };
        if (!find_virtual(&tmp)) {
            PLH_WARN(MOD, "virtual output '%s' removed externally", ext_vout_name);
            ext_vout_active = 0;
            ext_vout_name[0] = '\0';
            ext_mode_applied = 0;
            active_comp = VOUT_COMP_NONE;
            memset(&cur, 0, sizeof cur);
            nowners = 0;
        }
    }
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
    if (!vout_backend_alive() && !creating && detect_compositor() == VOUT_COMP_NONE)
        return PLH_E_NOENT;
    struct plh_client *tag = (struct plh_client *)owner_tag;
    struct plh_vout_create rq = { w, h, 0, 0 };
    request_create(tag, NULL, &rq);
    if (owner_idx(tag) >= 0 && vout_backend_alive()) return PLH_OK;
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
    reap_pending_pids();
    if (!env_flag("PLH_VIRTUAL_DISPLAY_AUTO")) { keeper_release("PLH_VIRTUAL_DISPLAY_AUTO is off"); keeper_zero_ticks = 0; return; }
    struct plh_cap_output outs[CAP_MAX_OUTPUTS];
    int n = cap_outputs_query(outs, CAP_MAX_OUTPUTS);
    if (n < 0) return;                            /* compositor unreachable: no decision */
    int real = 0;
    for (int i = 0; i < n; i++) if (!(outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL)) real++;
    if (env_flag("PLH_FAKE_NO_OUTPUTS")) real = 0;
    if (real > 0) { keeper_zero_ticks = 0; keeper_release("a real output is back"); return; }
    if (keeper_owned() && !vout_backend_alive()) {   /* compositor closed it: own a new one */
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
    vout_backend_stop();
    reap_pending_pids();
}
