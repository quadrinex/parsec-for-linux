/* cap_service.c — capture service (0x01xx) of the plh-bridge daemon. Owner: capture. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <drm/drm_fourcc.h>
#include "cap_internal.h"

#define MOD "capture"

static struct cap_stream *streams;
static uint32_t next_stream_id = 1;
static pthread_mutex_t cap_export_mu = PTHREAD_MUTEX_INITIALIZER;
static int cursor_vis_notified = -1;

/* Aggregate cursor visibility across active streams and notify the input service on change.
 * When no stream reports a hidden cursor (or all streams close), resets to 1 (visible)
 * so relative mouse mode cannot get stuck active. */
static void cursor_vis_update(void)
{
    int any_reported = 0;
    int any_visible = 0;
    for (struct cap_stream *cur = streams; cur; cur = cur->next) {
        if (cur->dead) continue;
        if (cur->last_cursor.stream_id) {
            any_reported = 1;
            if (cur->last_cursor.visible) {
                any_visible = 1;
                break;
            }
        }
    }
    int vis = (!any_reported || any_visible) ? 1 : 0;
    if (vis != cursor_vis_notified) {
        cursor_vis_notified = vis;
        plh_input_notify_cursor_visible(vis);
    }
}

struct cap_frame_ref {
    struct cap_stream *s;
    uint32_t           slot;
};

static uint32_t fmt_to_drm_fourcc(uint32_t fmt)
{
    switch (fmt) {
    case PLH_FMT_BGRA8:  return DRM_FORMAT_ARGB8888;
    case PLH_FMT_BGRX8:  return DRM_FORMAT_XRGB8888;
    case PLH_FMT_RGBA8:  return DRM_FORMAT_ABGR8888;
    case PLH_FMT_RGBX8:  return DRM_FORMAT_XBGR8888;
    case PLH_FMT_NV12:   return DRM_FORMAT_NV12;
#ifdef DRM_FORMAT_P010
    case PLH_FMT_P010:   return DRM_FORMAT_P010;
#endif
#ifdef DRM_FORMAT_ABGR2101010
    case PLH_FMT_RGBA10: return DRM_FORMAT_ABGR2101010;
#endif
#ifdef DRM_FORMAT_ARGB2101010
    case PLH_FMT_BGRA10: return DRM_FORMAT_ARGB2101010;
#endif
    default:             return DRM_FORMAT_ARGB8888;
    }
}

static void slot_clear_dmabuf_locked(struct cap_slot_dmabuf *d)
{
    if (!d) return;
    if (d->has_dmabuf) {
        int np = d->num_planes;
        if (np > 4) np = 4;
        for (int i = 0; i < np; i++) {
            if (d->fd[i] >= 0) {
                close(d->fd[i]);
                d->fd[i] = -1;
            }
        }
        d->has_dmabuf = 0;
        d->num_planes = 0;
    }
}

static void stream_destroy_resources(struct cap_stream *s)
{
    for (uint32_t i = 0; i < PLH_CAP_MAX_SLOTS; i++)
        slot_clear_dmabuf_locked(&s->slot_dmabuf[i]);
    plh_shm_destroy(&s->shm);
    free(s);
}

static const struct cap_backend_ops *backend_by_id(uint32_t id)
{
    switch (id) {
    case PLH_CAP_BACKEND_TEST: return &cap_backend_test;
    case PLH_CAP_BACKEND_PORTAL: return &cap_backend_portal;
    case PLH_CAP_BACKEND_KWIN: return &cap_backend_kwin;
    case PLH_CAP_BACKEND_X11: return &cap_backend_x11;
    default: return NULL;
    }
}

static uint32_t default_backend(void)
{
    const char *b = plh_cfg.cap_backend;
    if (!b || !strcmp(b, "auto")) return PLH_CAP_BACKEND_AUTO;
    if (!strcmp(b, "test")) return PLH_CAP_BACKEND_TEST;
    if (!strcmp(b, "portal")) return PLH_CAP_BACKEND_PORTAL;
    if (!strcmp(b, "kwin")) return PLH_CAP_BACKEND_KWIN;
    if (!strcmp(b, "x11")) return PLH_CAP_BACKEND_X11;
    return PLH_CAP_BACKEND_AUTO;
}

static struct cap_stream *find_stream(struct plh_client *c, uint32_t id)
{
    for (struct cap_stream *s = streams; s; s = s->next)
        if (s->id == id && s->client == c) return s;
    return NULL;
}

int cap_has_virtual_stream(void)
{
    for (struct cap_stream *s = streams; s; s = s->next)
        if ((s->out.flags & PLH_CAP_OUTPUT_VIRTUAL) || s->failover_vout) return 1;
    return 0;
}

/* ---------------------------------------------------------------- API backends */
uint8_t *cap_stream_begin_frame(struct cap_stream *s, uint32_t *slot_out)
{
    s->captured++;
    pthread_mutex_lock(&cap_export_mu);
    for (uint32_t i = 0; i < s->slot_count; i++) {
        uint32_t k = (s->next_slot + i) % s->slot_count;
        if (!s->slot_held[k] && s->slot_enc_ref[k] == 0) {
            s->slot_frame_id[k] = 0;
            slot_clear_dmabuf_locked(&s->slot_dmabuf[k]);
            s->writing = (int)k;
            pthread_mutex_unlock(&cap_export_mu);
            *slot_out = k;
            return (uint8_t *)s->shm.map + s->slot_offset + (uint64_t)k * s->slot_size;
        }
    }
    pthread_mutex_unlock(&cap_export_mu);
    s->dropped++;
    s->dropped_since++;
    return NULL;
}

void cap_stream_attach_dmabuf(struct cap_stream *s, uint32_t slot, const struct plh_cap_frame_view *dmabuf)
{
    if (!s || !dmabuf || slot >= s->slot_count || !dmabuf->is_dmabuf) return;
    if (dmabuf->num_planes < 1 || dmabuf->num_planes > 4) return;
    int duped[4] = { -1, -1, -1, -1 };
    for (int i = 0; i < dmabuf->num_planes; i++) {
        if (dmabuf->fd[i] < 0) goto fail;
        duped[i] = fcntl(dmabuf->fd[i], F_DUPFD_CLOEXEC, 0);
        if (duped[i] < 0) goto fail;
    }
    pthread_mutex_lock(&cap_export_mu);
    struct cap_slot_dmabuf *d = &s->slot_dmabuf[slot];
    slot_clear_dmabuf_locked(d);
    d->has_dmabuf = 1;
    d->drm_fourcc = dmabuf->drm_fourcc;
    d->width = dmabuf->width;
    d->height = dmabuf->height;
    d->modifier = dmabuf->modifier;
    d->num_planes = dmabuf->num_planes;
    d->buf_key = dmabuf->buf_key;
    for (int i = 0; i < dmabuf->num_planes; i++) {
        d->fd[i] = duped[i];
        d->offset[i] = dmabuf->offset[i];
        d->pitch[i] = dmabuf->pitch[i];
        d->obj_size[i] = dmabuf->obj_size[i];
    }
    for (int i = dmabuf->num_planes; i < 4; i++) {
        d->fd[i] = -1;
        d->offset[i] = 0;
        d->pitch[i] = 0;
        d->obj_size[i] = 0;
    }
    pthread_mutex_unlock(&cap_export_mu);
    return;
fail:
    for (int i = 0; i < 4; i++)
        if (duped[i] >= 0) close(duped[i]);
}

void cap_stream_drop_frame(struct cap_stream *s)
{
    pthread_mutex_lock(&cap_export_mu);
    if (s->writing >= 0 && (uint32_t)s->writing < s->slot_count) {
        s->slot_frame_id[s->writing] = 0;
        if (s->slot_enc_ref[s->writing] == 0)
            slot_clear_dmabuf_locked(&s->slot_dmabuf[s->writing]);
    }
    s->writing = -1;
    pthread_mutex_unlock(&cap_export_mu);
    s->dropped++;
    s->dropped_since++;
}

void cap_stream_commit_frame_dirty(struct cap_stream *s, uint32_t slot, uint64_t pts_ns, uint32_t flags,
                                   const struct plh_rect *dirty, uint32_t ndirty)
{
    s->writing = -1;
    if (slot >= s->slot_count) return;
    if (!dirty) ndirty = 0;
    uint64_t now = plh_now_ns();
    uint64_t fid = PLH_FRAME_ID(s->id, ++s->frame_no);
    struct plh_cap_frame f = {
        .stream_id = s->id, .slot = slot, .frame_id = fid,
        .pts_ns = pts_ns, .ready_ns = now, .width = s->width, .height = s->height,
        .stride = s->stride, .format = s->format, .flags = flags,
        .dropped = (uint32_t)s->dropped_since,
        .dirty_count = ndirty,
    };
    pthread_mutex_lock(&cap_export_mu);
    s->slot_frame_id[slot] = fid;
    s->slot_format[slot] = s->format;
    s->slot_held[slot] = 1;
    pthread_mutex_unlock(&cap_export_mu);

    int rc;
    if (ndirty > 0) {
        rc = plh_send2(s->client, PLH_MSG_CAP_FRAME, PLH_F_EVENT, 0,
                       &f, sizeof f, dirty, ndirty * (uint32_t)sizeof(dirty[0]));
    } else {
        rc = plh_send_event(s->client, PLH_MSG_CAP_FRAME, &f, sizeof f);
    }
    if (rc < 0) {
        pthread_mutex_lock(&cap_export_mu);
        s->slot_held[slot] = 0;
        s->slot_frame_id[slot] = 0;
        if (s->slot_enc_ref[slot] == 0)
            slot_clear_dmabuf_locked(&s->slot_dmabuf[slot]);
        pthread_mutex_unlock(&cap_export_mu);
        s->dropped++;
        s->dropped_since++;
        return;
    }
    s->last_copy_ns = now > pts_ns ? now - pts_ns : 0;
    s->next_slot = (slot + 1) % s->slot_count;
    s->dropped_since = 0;
    s->sent++;
    s->last_sent_ns = now;
}

void cap_stream_commit_frame(struct cap_stream *s, uint32_t slot, uint64_t pts_ns, uint32_t flags)
{
    cap_stream_commit_frame_dirty(s, slot, pts_ns, flags, NULL, 0);
}

/* ---------------------------------------------------------------- encode handoff (thread-safe) */
int plh_cap_acquire_frame(uint64_t frame_id, struct plh_cap_frame_view *out)
{
    if (!out || frame_id == 0) return -1;
    memset(out, 0, sizeof *out);
    for (int i = 0; i < 4; i++) out->fd[i] = -1;

    struct cap_frame_ref *ref = malloc(sizeof *ref);
    if (!ref) return -1;

    uint32_t sid = PLH_FRAME_STREAM(frame_id);
    pthread_mutex_lock(&cap_export_mu);
    struct cap_stream *s = NULL;
    for (struct cap_stream *cur = streams; cur; cur = cur->next) {
        if (!cur->dead && cur->id == sid) { s = cur; break; }
    }
    if (!s) {
        pthread_mutex_unlock(&cap_export_mu);
        free(ref);
        return -1;
    }
    uint32_t slot = s->slot_count;
    for (uint32_t i = 0; i < s->slot_count; i++) {
        if (s->slot_frame_id[i] == frame_id) { slot = i; break; }
    }
    if (slot >= s->slot_count) {
        pthread_mutex_unlock(&cap_export_mu);
        free(ref);
        return -1;
    }

    s->slot_enc_ref[slot]++;
    s->total_enc_refs++;

    const struct cap_slot_dmabuf *dm = &s->slot_dmabuf[slot];
    if (dm->has_dmabuf && dm->num_planes >= 1 && dm->num_planes <= 4) {
        int np = dm->num_planes;
        int ok = 1;
        for (int i = 0; i < np; i++) {
            if (dm->fd[i] < 0) { ok = 0; break; }
            out->fd[i] = fcntl(dm->fd[i], F_DUPFD_CLOEXEC, 0);
            if (out->fd[i] < 0) { ok = 0; break; }
        }
        if (!ok) {
            for (int i = 0; i < np; i++) {
                if (out->fd[i] >= 0) { close(out->fd[i]); out->fd[i] = -1; }
            }
            s->slot_enc_ref[slot]--;
            s->total_enc_refs--;
            pthread_mutex_unlock(&cap_export_mu);
            free(ref);
            return -1;
        }
        out->is_dmabuf = 1;
        out->drm_fourcc = dm->drm_fourcc;
        out->width = dm->width;
        out->height = dm->height;
        out->modifier = dm->modifier;
        out->num_planes = np;
        out->buf_key = dm->buf_key;
        for (int i = 0; i < np; i++) {
            out->offset[i] = dm->offset[i];
            out->pitch[i] = dm->pitch[i];
            out->obj_size[i] = dm->obj_size[i];
        }
    } else {
        out->is_dmabuf = 0;
        out->drm_fourcc = fmt_to_drm_fourcc(s->slot_format[slot] ? s->slot_format[slot] : s->format);
        out->width = s->width;
        out->height = s->height;
        out->modifier = DRM_FORMAT_MOD_LINEAR;
        out->cpu_ptr = (const uint8_t *)s->shm.map + s->slot_offset + (uint64_t)slot * s->slot_size;
        out->cpu_stride = s->stride;
    }

    ref->s = s;
    ref->slot = slot;
    out->internal_ref = ref;
    pthread_mutex_unlock(&cap_export_mu);
    return 0;
}

void plh_cap_release_frame(struct plh_cap_frame_view *v)
{
    if (!v) return;
    if (v->is_dmabuf) {
        int np = v->num_planes;
        if (np > 4) np = 4;
        for (int i = 0; i < np; i++) {
            if (v->fd[i] >= 0) {
                close(v->fd[i]);
                v->fd[i] = -1;
            }
        }
    }
    struct cap_frame_ref *ref = v->internal_ref;
    v->internal_ref = NULL;
    v->cpu_ptr = NULL;
    if (!ref) return;

    struct cap_stream *s = ref->s;
    uint32_t slot = ref->slot;
    free(ref);

    int do_free = 0;
    pthread_mutex_lock(&cap_export_mu);
    if (slot < PLH_CAP_MAX_SLOTS && s->slot_enc_ref[slot] > 0)
        s->slot_enc_ref[slot]--;
    if (s->total_enc_refs > 0)
        s->total_enc_refs--;
    if (s->dead && s->total_enc_refs == 0)
        do_free = 1;
    pthread_mutex_unlock(&cap_export_mu);

    if (do_free)
        stream_destroy_resources(s);
}

void cap_stream_cursor(struct cap_stream *s, int visible, int32_t x, int32_t y, const uint8_t *bgra,
                       uint32_t w, uint32_t h, uint32_t src_stride, int32_t hot_x, int32_t hot_y)
{
    struct plh_cap_cursor c = s->last_cursor;
    c.stream_id = s->id;
    c.visible = visible ? 1 : 0;
    c.x = x;
    c.y = y;
    c.hot_x = hot_x;
    c.hot_y = hot_y;
    c.pts_ns = plh_now_ns();
    c.shape_changed = 0;
    if (bgra && w && h) {
        if (w > s->cursor_max) w = s->cursor_max;
        if (h > s->cursor_max) h = s->cursor_max;
        s->cursor_serial++;
        uint8_t *dst = (uint8_t *)s->shm.map + s->cursor_offset + (uint64_t)(s->cursor_serial & 1) * s->cursor_size;
        for (uint32_t row = 0; row < h; row++) memcpy(dst + (size_t)row * w * 4, bgra + (size_t)row * src_stride, (size_t)w * 4);
        c.shape_serial = s->cursor_serial;
        c.shape_changed = 1;
        c.width = w; c.height = h;
    }
    if (!c.shape_changed && c.visible == s->last_cursor.visible && c.x == s->last_cursor.x && c.y == s->last_cursor.y &&
        c.hot_x == s->last_cursor.hot_x && c.hot_y == s->last_cursor.hot_y && s->last_cursor.stream_id)
        return;
    s->last_cursor = c;
    cursor_vis_update();
    plh_send_event(s->client, PLH_MSG_CAP_CURSOR, &c, sizeof c);
}

void cap_stream_state(struct cap_stream *s, uint32_t state, int32_t status, const char *msg)
{
    struct plh_cap_state st = { .stream_id = s->id, .state = state, .status = status };
    if (msg) strncpy(st.message, msg, sizeof st.message - 1);
    PLH_INFO(MOD, "stream %u (%s/%s): state %u %d %s", s->id, s->out.name, s->be ? s->be->name : "?", state, status, msg ? msg : "");
    if (!s->opened) {
        s->deferred_state = st;
        s->pending_state = 1;
        return;
    }
    plh_send_event(s->client, PLH_MSG_CAP_STATE, &st, sizeof st);
}

static void failover_cancel(struct cap_stream *s)
{
    if (s->failover_tfd >= 0) {
        plh_timer_del(s->failover_tfd);
        s->failover_tfd = -1;
    }
    s->failover_tries = 0;
}

static void failover_tick(void *data)
{
    struct cap_stream *s = data;
    if (!s || s->dead || !s->be) {
        if (s) failover_cancel(s);
        return;
    }
    s->failover_tries++;

    struct plh_cap_output outs[CAP_MAX_OUTPUTS];
    int n = cap_outputs_query(outs, CAP_MAX_OUTPUTS);
    const struct plh_cap_output *pick = NULL;
    int pick_kind = 0; /* 1 = same output, 2 = other real output, 3 = virtual output */

    /* 1. Same output back with matching resolution (brief hotplug / mode reset) */
    for (int i = 0; i < n; i++) {
        if (!strcmp(outs[i].name, s->out.name) &&
            outs[i].width == s->width && outs[i].height == s->height) {
            pick = &outs[i];
            pick_kind = 1;
            break;
        }
    }
    /* 2. Another real output with matching resolution (prefer PLH_DEFAULT_DISPLAY, then primary) */
    if (!pick) {
        const char *def_disp = getenv("PLH_DEFAULT_DISPLAY");
        if (def_disp && (!*def_disp || !strcasecmp(def_disp, "auto"))) def_disp = NULL;
        for (int i = 0; i < n; i++) {
            if (outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL) continue;
            if (outs[i].width != s->width || outs[i].height != s->height) continue;
            if (def_disp && !strcasecmp(outs[i].name, def_disp)) {
                pick = &outs[i];
                pick_kind = 2;
                break;
            }
            if (!pick || (outs[i].flags & PLH_CAP_OUTPUT_PRIMARY)) {
                pick = &outs[i];
                pick_kind = 2;
            }
        }
    }
    /* 3. All real outputs are off: if PLH_VIRTUAL_DISPLAY_AUTO is on, fail over onto a matching virtual output */
    int real_count = 0;
    for (int i = 0; i < n; i++) {
        if (!(outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL))
            real_count++;
    }
    if (!pick && real_count == 0 && cap_vout_auto_enabled()) {
        int vr = cap_vout_stream_acquire(s, s->width, s->height);
        if (vr == PLH_OK || vr == PLH_E_AGAIN)
            s->failover_vout = 1;
        for (int i = 0; i < n; i++) {
            if (!(outs[i].flags & PLH_CAP_OUTPUT_VIRTUAL)) continue;
            if (outs[i].width == s->width && outs[i].height == s->height) {
                pick = &outs[i];
                pick_kind = 3;
                break;
            }
        }
    }

    if (pick) {
        struct plh_cap_output prev = s->out;
        s->out = *pick;
        s->writing = -1;
        int r = s->be->start(s, &s->out);
        if (r == PLH_OK || r == PLH_E_AGAIN) {
            failover_cancel(s);
            if (pick_kind != 3 && s->failover_vout) {
                cap_vout_stream_release(s);
                s->failover_vout = 0;
            }
            if (pick_kind == 1)
                PLH_INFO(MOD, "stream %u: recovered seamlessly on %s (%ux%u)",
                         s->id, s->out.name, s->width, s->height);
            else
                PLH_INFO(MOD, "stream %u: output %s lost -> switched seamlessly to %s (%ux%u)",
                         s->id, prev.name, s->out.name, s->width, s->height);
            return;
        }
        s->out = prev;
    }

    /* Give up after ~3 s (20 * 150 ms) and let the client receive CLOSED / ACCESS_LOST. */
    if (s->failover_tries >= 20) {
        failover_cancel(s);
        if (s->failover_vout) {
            cap_vout_stream_release(s);
            s->failover_vout = 0;
        }
        cap_stream_state(s, PLH_CAP_STATE_CLOSED, 0, s->failover_reason);
    }
}

void cap_stream_backend_lost(struct cap_stream *s, const char *reason)
{
    if (!s || s->dead) return;
    if (!s->opened || !s->be || (s->out.flags & PLH_CAP_OUTPUT_VIRTUAL)) {
        cap_stream_state(s, PLH_CAP_STATE_CLOSED, 0, reason);
        return;
    }
    if (s->failover_tfd >= 0) return; /* failover already active */
    snprintf(s->failover_reason, sizeof s->failover_reason, "%s", reason ? reason : "backend closed");
    s->failover_tries = 0;
    PLH_WARN(MOD, "stream %u (%s): %s; attempting seamless failover", s->id, s->out.name, s->failover_reason);
    s->failover_tfd = plh_timer_add(150000000ull, 150000000ull, failover_tick, s);
    if (s->failover_tfd < 0)
        cap_stream_state(s, PLH_CAP_STATE_CLOSED, 0, s->failover_reason);
}

/* ---------------------------------------------------------------- stream */
static void stream_close(struct cap_stream *s)
{
    failover_cancel(s);
    int was_virt = ((s->out.flags & PLH_CAP_OUTPUT_VIRTUAL) != 0) || s->failover_vout;
    if (s->failover_vout) {
        cap_vout_stream_release(s);
        s->failover_vout = 0;
    }
    if (s->be && s->be->stop) {
        s->be->stop(s);
        s->be = NULL;
    }
    int can_free = 0;
    pthread_mutex_lock(&cap_export_mu);
    struct cap_stream **pp;
    for (pp = &streams; *pp; pp = &(*pp)->next)
        if (*pp == s) { *pp = s->next; break; }
    s->dead = 1;
    can_free = (s->total_enc_refs == 0);
    pthread_mutex_unlock(&cap_export_mu);

    cursor_vis_update();

    PLH_INFO(MOD, "stream %u closed (captured %llu sent %llu dropped %llu%s)", s->id,
             (unsigned long long)s->captured, (unsigned long long)s->sent, (unsigned long long)s->dropped,
             can_free ? "" : ", deferred free pending encode refs");
    if (can_free)
        stream_destroy_resources(s);
    if (was_virt) cap_vout_stream_closed();
}

static void handle_open(struct plh_client *c, const struct plh_msg_hdr *h, const void *p)
{
    struct plh_cap_open req = { 0 };
    memcpy(&req, p, h->size < sizeof req ? h->size : sizeof req);
    struct plh_cap_output outs[CAP_MAX_OUTPUTS];
    int n = cap_outputs_query(outs, CAP_MAX_OUTPUTS);
    const struct plh_cap_output *out = NULL;
    for (int i = 0; i < n; i++) if (outs[i].output_id == req.output_id) out = &outs[i];
    uint32_t bid = req.backend ? req.backend : default_backend();
    if (!out && bid == PLH_CAP_BACKEND_TEST && n <= 0 && req.output_id >= 1 && req.output_id <= 3) {
        /* without Wayland: 3 fake outputs for the test pattern */
        static struct plh_cap_output fake;
        memset(&fake, 0, sizeof fake);
        fake.output_id = req.output_id; fake.x = (int32_t)(req.output_id - 1) * 1920; fake.width = 1920;
        fake.height = 1080; fake.refresh_mhz = 60000; fake.scale_x1000 = 1000;
        snprintf(fake.name, sizeof fake.name, "TEST-%u", req.output_id);
        out = &fake;
    }
    if (!out) { plh_reply_error(c, h, PLH_E_NOENT, "unknown output %u", req.output_id); return; }
    if (out->width < 1 || out->height < 1 || out->width > 16384 || out->height > 16384) {
        plh_reply_error(c, h, PLH_E_INVAL, "invalid output size %ux%u", out->width, out->height);
        return;
    }
    uint64_t stride64 = (uint64_t)out->width * 4;
    if (stride64 * out->height + 4095 > UINT32_MAX) {
        plh_reply_error(c, h, PLH_E_INVAL, "output buffer too large %ux%u", out->width, out->height);
        return;
    }

    struct cap_stream *s = calloc(1, sizeof *s);
    if (!s) { plh_reply_error(c, h, PLH_E_NOMEM, "memory"); return; }
    for (uint32_t i = 0; i < PLH_CAP_MAX_SLOTS; i++)
        for (int j = 0; j < 4; j++)
            s->slot_dmabuf[i].fd[j] = -1;
    s->id = next_stream_id++;
    s->client = c;
    s->out = *out;
    s->flags = req.flags ? req.flags : PLH_CAP_F_CURSOR_METADATA;
    s->max_fps = req.max_fps;
    s->format = req.format ? req.format : PLH_FMT_BGRA8;
    if (s->format != PLH_FMT_BGRA8 && s->format != PLH_FMT_BGRX8) s->format = PLH_FMT_BGRA8;
    s->writing = -1;
    s->failover_tfd = -1;
    s->width = out->width;
    s->height = out->height;
    s->stride = s->width * 4;
    s->slot_count = req.slot_count ? req.slot_count : 3;
    if (s->slot_count < 2) s->slot_count = 2;
    if (s->slot_count > PLH_CAP_MAX_SLOTS) s->slot_count = PLH_CAP_MAX_SLOTS;
    s->slot_size = (uint32_t)(((uint64_t)s->stride * s->height + 4095) & ~4095ull);
    s->slot_offset = 4096;
    s->cursor_max = 256;
    s->cursor_size = s->cursor_max * s->cursor_max * 4;
    s->cursor_offset = s->slot_offset + (uint64_t)s->slot_count * s->slot_size;
    uint64_t total = s->cursor_offset + 2ull * s->cursor_size;
    char tag[32];
    snprintf(tag, sizeof tag, "cap%u", s->id);
    if (plh_shm_create(&s->shm, tag, total) < 0) {
        free(s);
        plh_reply_error(c, h, PLH_E_NOMEM, "shm %llu bytes", (unsigned long long)total);
        return;
    }
    s->hdr = s->shm.map;
    *s->hdr = (struct plh_cap_shm_header){ PLH_CAP_SHM_MAGIC, 1, s->width, s->height, s->stride, s->format,
                                           s->slot_count, s->slot_size, s->slot_offset, s->cursor_offset,
                                           s->cursor_size, s->cursor_max };

    /* AUTO: detection from the session (cap_detect.c) */
    const struct cap_backend_ops *order[6] = { 0 };
    if (bid == PLH_CAP_BACKEND_AUTO) cap_detect_order(order, 5);
    else order[0] = backend_by_id(bid);
    if (!order[0]) { plh_shm_destroy(&s->shm); free(s); plh_reply_error(c, h, PLH_E_INVAL, "backend %u", bid); return; }

    struct plh_cap_open_reply r = { 0 };
    int rc = PLH_E_UNKNOWN;
    pthread_mutex_lock(&cap_export_mu);
    s->next = streams;
    streams = s;
    pthread_mutex_unlock(&cap_export_mu);
    for (int i = 0; order[i]; i++) {
        s->be = order[i];
        s->pending_state = 0;
        rc = s->be->start(s, out);
        if (rc == PLH_OK || rc == PLH_E_AGAIN) break;
        PLH_WARN(MOD, "backend %s unavailable for %s (%d)", s->be->name, out->name, rc);
        s->be_data = NULL;
    }
    if (rc != PLH_OK && rc != PLH_E_AGAIN) {
        s->be = NULL;
        stream_close(s);
        plh_reply_error(c, h, rc, "no capture backend started for %s", out->name);
        return;
    }
    r.status = rc;
    r.stream_id = s->id;
    r.width = s->width; r.height = s->height; r.stride = s->stride; r.format = s->format;
    r.slot_count = s->slot_count; r.slot_size = s->slot_size; r.slot_offset = s->slot_offset;
    r.cursor_offset = s->cursor_offset; r.cursor_size = s->cursor_size; r.cursor_max = s->cursor_max;
    r.shm_size = s->shm.size;
    r.backend = s->be->id;
    snprintf(r.shm_name, sizeof r.shm_name, "%s", s->shm.name);
    PLH_INFO(MOD, "stream %u: client %u, output %s (%d,%d %ux%u), backend %s, shm %s", s->id, plh_client_id(c),
             out->name, out->x, out->y, out->width, out->height, s->be->name, s->shm.name);
    plh_reply(c, h, &r, sizeof r);
    s->opened = 1;
    if (s->pending_state) {
        s->pending_state = 0;
        plh_send_event(s->client, PLH_MSG_CAP_STATE, &s->deferred_state, sizeof s->deferred_state);
    }
}

static void handle(struct plh_client *c, const struct plh_msg_hdr *h, const void *p)
{
    switch (h->type) {
    case PLH_MSG_CAP_LIST_OUTPUTS: {
        cap_vout_subscribe(c);
        struct plh_cap_output outs[CAP_MAX_OUTPUTS];
        int n = cap_outputs_query(outs, CAP_MAX_OUTPUTS);
        if (n < 0) { plh_reply_error(c, h, PLH_E_IO, "cannot enumerate outputs"); return; }
        struct plh_cap_output_list l = { (uint32_t)n, 0 };
        plh_send2(c, h->type, PLH_F_REPLY, h->seq, &l, sizeof l, outs, (uint32_t)(n * (int)sizeof outs[0]));
        break;
    }
    case PLH_MSG_CAP_OPEN:
        cap_vout_subscribe(c);
        handle_open(c, h, p);
        break;
    case PLH_MSG_CAP_CLOSE: {
        struct plh_cap_stream_ref ref = { 0 };
        memcpy(&ref, p, h->size < sizeof ref ? h->size : sizeof ref);
        struct cap_stream *s = find_stream(c, ref.stream_id);
        if (!s) { plh_reply_error(c, h, PLH_E_NOENT, "stream %u", ref.stream_id); return; }
        stream_close(s);
        plh_reply(c, h, NULL, 0);
        break;
    }
    case PLH_MSG_CAP_RELEASE: {
        struct plh_cap_release rel = { 0 };
        memcpy(&rel, p, h->size < sizeof rel ? h->size : sizeof rel);
        struct cap_stream *s = find_stream(c, rel.stream_id);
        if (s && rel.slot < s->slot_count) {
            pthread_mutex_lock(&cap_export_mu);
            s->slot_held[rel.slot] = 0;
            pthread_mutex_unlock(&cap_export_mu);
        }
        break;
    }
    case PLH_MSG_CAP_STATS: {
        struct plh_cap_stream_ref ref = { 0 };
        memcpy(&ref, p, h->size < sizeof ref ? h->size : sizeof ref);
        struct cap_stream *s = find_stream(c, ref.stream_id);
        if (!s) { plh_reply_error(c, h, PLH_E_NOENT, "stream %u", ref.stream_id); return; }
        struct plh_cap_stats st = { s->id, 0, s->captured, s->sent, s->dropped, s->last_copy_ns };
        plh_reply(c, h, &st, sizeof st);
        break;
    }
    case PLH_MSG_VOUT_CREATE:
    case PLH_MSG_VOUT_DESTROY:
    case PLH_MSG_DISPLAY_STATE:
        cap_vout_handle(c, h, p);
        break;
    default:
        if (h->seq) plh_reply_error(c, h, PLH_E_UNKNOWN, "type 0x%04x", h->type);
    }
}

static void client_gone(struct plh_client *c)
{
    cap_vout_client_gone(c);
    struct cap_stream *s = streams;
    while (s) {
        struct cap_stream *n = s->next;
        if (s->client == c) stream_close(s);
        s = n;
    }
}

static void fini(void)
{
    while (streams) stream_close(streams);
    cap_vout_fini();
    cap_outputs_wl_fini();
}

static int init(void)
{
    if (cap_outputs_wl_init(cap_vout_on_outputs_changed) == 0)
        PLH_INFO(MOD, "persistent Wayland output watcher active");
    return cap_vout_init();
}

static const struct plh_service cap_service = {
    .name = "capture", .id = PLH_SVC_CAPTURE, .init = init, .handle = handle, .client_gone = client_gone, .fini = fini,
};
PLH_SERVICE_REGISTER(cap_service)
