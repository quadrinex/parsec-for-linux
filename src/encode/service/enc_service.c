/* Encode service (0x02) of the plh-bridge daemon. Owner: encodeur.
 * One session = one plh_encoder + one shm (input slots + output area) + one worker thread.
 * Frames are encoded off the epoll thread and replies posted back via eventfd so plh-bridge
 * never stalls capture/input events during VA-API or software encode. */
#define _GNU_SOURCE
#include "plh_bridge.h"
#include "../proto/plh_proto_encode.h"
#include "plh_enc.h"

#include <drm_fourcc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define MOD "encode"
#define MAX_SESSIONS 4
#define DMABUF_CACHE_SIZE 8

struct dmabuf_cache_entry {
    uint64_t     key;
    plh_surface *surf;
    uint64_t     lru;
};

struct enc_session {
    uint32_t           id;
    struct plh_client *client;
    plh_encoder       *enc;
    plh_enc_params     p;
    uint32_t           cur_bitrate, cur_peak_bitrate;
    struct plh_shm     shm;
    uint32_t           in_format, in_stride, in_slot_count;
    uint64_t           in_offset, in_slot_size, out_offset, out_size;
    plh_surface       *surf_rgb, *surf_nv12;
    uint32_t           surf_rgb_fourcc;
    uint32_t           surf_yuv_fourcc;
    struct dmabuf_cache_entry db_cache[DMABUF_CACHE_SIZE];
    uint64_t           db_lru_clock;

    uint8_t            extradata[512];
    int                extradata_len;
    int                active_counted;

    pthread_t          worker;
    int                worker_started;
    pthread_mutex_t    mu;
    pthread_cond_t     cv;
    int                sync_init;
    int                done_efd;
    int                done_efd_added;

    /* Protected by mu: */
    int                job_pending;
    int                worker_busy;
    int                job_done;
    int                stop;
    int                client_dead;

    struct plh_msg_hdr   req_hdr;
    struct plh_enc_frame req_frame;

    int                recfg_pending;
    uint32_t           recfg_flags;
    uint32_t           recfg_br, recfg_peak;
    uint32_t           recfg_fps_n, recfg_fps_d;
    uint32_t           recfg_qp_i, recfg_qp_p;

    int                res_status;
    int                res_used_dmabuf;
    char               res_err[128];
    struct plh_enc_frame_reply res_rep;
};

struct enc_client {
    struct enc_session *s[MAX_SESSIONS];
};

static uint32_t next_session_id = 1;
static plh_enc_caps g_caps;
static struct plh_enc_stats g_stats;

static uint32_t drm_of(uint32_t f)
{
    switch (f) {
    case PLH_FMT_BGRA8:  return DRM_FORMAT_ARGB8888;
    case PLH_FMT_BGRX8:  return DRM_FORMAT_XRGB8888;
    case PLH_FMT_RGBA8:  return DRM_FORMAT_ABGR8888;
    case PLH_FMT_RGBX8:  return DRM_FORMAT_XBGR8888;
    case PLH_FMT_NV12:   return DRM_FORMAT_NV12;
    case PLH_FMT_P010:   return DRM_FORMAT_P010;
    case PLH_FMT_RGBA10: return DRM_FORMAT_ABGR2101010;
    case PLH_FMT_BGRA10: return DRM_FORMAT_ARGB2101010;
    }
    return 0;
}

static int is_semiplanar(uint32_t f)
{
    return f == PLH_FMT_NV12 || f == PLH_FMT_P010;
}

static void destroy_session(struct enc_session *s)
{
    if (!s) return;
    if (s->active_counted) {
        s->active_counted = 0;
        if (g_stats.active_sessions > 0) g_stats.active_sessions--;
        if (g_stats.active_sessions == 0) {
            g_stats.flags = 0;
            snprintf(g_stats.backend, sizeof g_stats.backend, "%s", g_caps.name);
        }
    }
    if (s->worker_started) {
        pthread_mutex_lock(&s->mu);
        s->stop = 1;
        s->client_dead = 1;
        pthread_cond_signal(&s->cv);
        pthread_mutex_unlock(&s->mu);
        pthread_join(s->worker, NULL);
        s->worker_started = 0;
    }
    if (s->done_efd_added) {
        plh_loop_del_fd(s->done_efd);
        s->done_efd_added = 0;
    }
    if (s->done_efd >= 0) {
        close(s->done_efd);
        s->done_efd = -1;
    }
    if (s->enc) {
        for (int i = 0; i < DMABUF_CACHE_SIZE; i++) {
            if (s->db_cache[i].surf) {
                plh_enc_release_surface(s->enc, s->db_cache[i].surf);
                s->db_cache[i].surf = NULL;
            }
        }
        plh_enc_release_surface(s->enc, s->surf_rgb);
        plh_enc_release_surface(s->enc, s->surf_nv12);
        plh_enc_destroy(s->enc);
    }
    if (s->shm.map) plh_shm_destroy(&s->shm);
    if (s->sync_init) {
        pthread_cond_destroy(&s->cv);
        pthread_mutex_destroy(&s->mu);
        s->sync_init = 0;
    }
    free(s);
}

static struct enc_client *get_client(struct plh_client *c, int create)
{
    struct enc_client *ec = plh_client_get_data(c, PLH_SVC_ENCODE);
    if (!ec && create) {
        ec = calloc(1, sizeof *ec);
        if (ec) plh_client_set_data(c, PLH_SVC_ENCODE, ec);
    }
    return ec;
}

static struct enc_session **find(struct plh_client *c, uint32_t id)
{
    struct enc_client *ec = get_client(c, 0);
    if (!ec) return NULL;
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (ec->s[i] && ec->s[i]->id == id) return &ec->s[i];
    return NULL;
}

static plh_surface *ensure_cpu_surface(struct enc_session *s, uint32_t fourcc, int semiplanar)
{
    plh_surface **surf = semiplanar ? &s->surf_nv12 : &s->surf_rgb;
    uint32_t *cur_fourcc = semiplanar ? &s->surf_yuv_fourcc : &s->surf_rgb_fourcc;
    if (*surf && *cur_fourcc != fourcc) {
        plh_enc_release_surface(s->enc, *surf);
        *surf = NULL;
    }
    if (!*surf) {
        *surf = plh_enc_alloc_surface(s->enc, fourcc);
        if (*surf) *cur_fourcc = fourcc;
    }
    return *surf;
}

static plh_surface *dmabuf_cache_get(struct enc_session *s, const struct plh_cap_frame_view *view,
                                     int *is_temp)
{
    *is_temp = 0;
    if (view->buf_key != 0) {
        for (int i = 0; i < DMABUF_CACHE_SIZE; i++) {
            if (s->db_cache[i].surf && s->db_cache[i].key == view->buf_key) {
                s->db_cache[i].lru = ++s->db_lru_clock;
                return s->db_cache[i].surf;
            }
        }
    }

    plh_dmabuf db;
    memset(&db, 0, sizeof db);
    db.drm_fourcc = view->drm_fourcc;
    db.width = view->width;
    db.height = view->height;
    db.modifier = view->modifier;
    db.num_planes = view->num_planes;
    for (int i = 0; i < 4; i++) {
        db.fd[i] = view->fd[i];
        db.offset[i] = view->offset[i];
        db.pitch[i] = view->pitch[i];
        db.obj_size[i] = view->obj_size[i];
    }

    plh_surface *surf = plh_enc_import_dmabuf(s->enc, &db);
    if (!surf) return NULL;

    if (view->buf_key == 0) {
        *is_temp = 1;
        return surf;
    }

    int slot = 0;
    for (int i = 0; i < DMABUF_CACHE_SIZE; i++) {
        if (!s->db_cache[i].surf) { slot = i; break; }
        if (s->db_cache[i].lru < s->db_cache[slot].lru) slot = i;
    }
    if (s->db_cache[slot].surf) {
        plh_enc_release_surface(s->enc, s->db_cache[slot].surf);
    }
    s->db_cache[slot].key = view->buf_key;
    s->db_cache[slot].surf = surf;
    s->db_cache[slot].lru = ++s->db_lru_clock;
    return surf;
}

static void run_encode_job(struct enc_session *s, const struct plh_enc_frame *f,
                           int *out_status, int *out_used_dmabuf,
                           char *out_err, size_t err_cap,
                           struct plh_enc_frame_reply *out_rep)
{
    memset(out_rep, 0, sizeof *out_rep);
    out_err[0] = '\0';
    *out_used_dmabuf = 0;

    plh_surface *surf = NULL;
    int temp_surf = 0;
    struct plh_cap_frame_view view;
    int have_view = 0;
    uint64_t upload_ns = 0;

    if (f->source == PLH_ENC_SRC_CAPTURE) {
        memset(&view, 0, sizeof view);
        if (plh_cap_acquire_frame(f->capture_frame_id, &view) < 0) {
            *out_status = PLH_E_NOENT;
            snprintf(out_err, err_cap, "capture frame unavailable");
            return;
        }
        have_view = 1;
        if (view.width != s->p.width || view.height != s->p.height) {
            *out_status = PLH_E_INVAL;
            snprintf(out_err, err_cap, "capture frame size %ux%u != session %ux%u",
                     view.width, view.height, s->p.width, s->p.height);
            goto out;
        }
        if (view.is_dmabuf) {
            surf = dmabuf_cache_get(s, &view, &temp_surf);
            if (surf) {
                upload_ns = 0;
                *out_used_dmabuf = 1;
            } else if (!view.cpu_ptr) {
                *out_status = PLH_E_IO;
                snprintf(out_err, err_cap, "%s", plh_enc_last_error(s->enc));
                goto out;
            }
        }
        if (!surf) {
            if (!view.cpu_ptr || !view.drm_fourcc) {
                *out_status = PLH_E_IO;
                snprintf(out_err, err_cap, "capture frame has no accessible pixel buffer");
                goto out;
            }
            int semiplanar = (view.drm_fourcc == DRM_FORMAT_NV12 || view.drm_fourcc == DRM_FORMAT_P010);
            surf = ensure_cpu_surface(s, view.drm_fourcc, semiplanar);
            if (!surf) {
                *out_status = PLH_E_IO;
                snprintf(out_err, err_cap, "%s", plh_enc_last_error(s->enc));
                goto out;
            }
            uint64_t uv_off = view.offset[1] ? view.offset[1]
                                             : (uint64_t)view.cpu_stride * view.height;
            uint32_t uv_stride = view.pitch[1] ? view.pitch[1] : view.cpu_stride;
            const void *planes[2] = { view.cpu_ptr, semiplanar ? view.cpu_ptr + uv_off : NULL };
            const uint32_t strides[2] = { view.cpu_stride, semiplanar ? uv_stride : 0 };
            uint64_t t0 = plh_now_ns();
            if (plh_enc_upload(s->enc, surf, planes, strides)) {
                *out_status = PLH_E_IO;
                snprintf(out_err, err_cap, "%s", plh_enc_last_error(s->enc));
                goto out;
            }
            upload_ns = plh_now_ns() - t0;
        }
    } else {
        uint32_t fourcc = drm_of(f->format);
        int semiplanar = is_semiplanar(f->format);
        surf = ensure_cpu_surface(s, fourcc, semiplanar);
        if (!surf) {
            *out_status = PLH_E_IO;
            snprintf(out_err, err_cap, "%s", plh_enc_last_error(s->enc));
            return;
        }
        const uint8_t *base = (const uint8_t *)s->shm.map + s->in_offset + f->slot * s->in_slot_size;
        const void *planes[2] = { base, semiplanar ? base + f->uv_offset : NULL };
        const uint32_t strides[2] = { f->stride, semiplanar ? f->stride : 0 };
        uint64_t t0 = plh_now_ns();
        if (plh_enc_upload(s->enc, surf, planes, strides)) {
            *out_status = PLH_E_IO;
            snprintf(out_err, err_cap, "%s", plh_enc_last_error(s->enc));
            return;
        }
        upload_ns = plh_now_ns() - t0;
    }

    plh_packet pk;
    if (plh_enc_encode(s->enc, surf, f->pts,
                       (f->flags & PLH_ENC_FRAME_F_FORCE_IDR) ? PLH_ENC_FORCE_IDR : 0, &pk)) {
        *out_status = PLH_E_IO;
        snprintf(out_err, err_cap, "%s", plh_enc_last_error(s->enc));
        goto out;
    }
    if (pk.size > s->out_size) {
        *out_status = PLH_E_NOMEM;
        snprintf(out_err, err_cap, "packet %zu exceeds output buffer %llu",
                 pk.size, (unsigned long long)s->out_size);
        goto out;
    }
    memcpy((uint8_t *)s->shm.map + s->out_offset, pk.data, pk.size);
    out_rep->status = PLH_OK;
    out_rep->keyframe = (uint32_t)pk.keyframe;
    out_rep->frame_index = pk.frame_index;
    out_rep->pts = pk.pts;
    out_rep->size = pk.size;
    out_rep->encode_ns = pk.t_done_ns - pk.t_submit_ns;
    out_rep->upload_ns = upload_ns;
    *out_status = PLH_OK;

out:
    if (temp_surf && surf) plh_enc_release_surface(s->enc, surf);
    if (have_view) plh_cap_release_frame(&view);
}

static void *enc_worker_main(void *arg)
{
    struct enc_session *s = arg;
    pthread_mutex_lock(&s->mu);
    for (;;) {
        while (!s->job_pending && !s->stop)
            pthread_cond_wait(&s->cv, &s->mu);
        if (s->stop) break;

        struct plh_enc_frame f = s->req_frame;
        s->job_pending = 0;
        s->worker_busy = 1;

        int do_recfg = s->recfg_pending;
        uint32_t rflags = s->recfg_flags;
        uint32_t rbr = s->recfg_br, rpeak = s->recfg_peak;
        uint32_t rfn = s->recfg_fps_n, rfd = s->recfg_fps_d;
        uint32_t rqi = s->recfg_qp_i, rqp = s->recfg_qp_p;
        s->recfg_pending = 0;
        s->recfg_flags = 0;
        s->recfg_qp_i = 0;
        s->recfg_qp_p = 0;
        pthread_mutex_unlock(&s->mu);

        if (do_recfg) {
            if ((rflags & PLH_ENC_RECFG_BITRATE) && plh_enc_set_bitrate(s->enc, rbr, rpeak))
                PLH_WARN(MOD, "session %u: deferred set_bitrate failed: %s",
                         s->id, plh_enc_last_error(s->enc));
            if ((rflags & PLH_ENC_RECFG_FPS) && plh_enc_set_fps(s->enc, rfn, rfd))
                PLH_WARN(MOD, "session %u: deferred set_fps failed: %s",
                         s->id, plh_enc_last_error(s->enc));
            if ((rflags & PLH_ENC_RECFG_QP) && plh_enc_set_qp(s->enc, rqi, rqp))
                PLH_WARN(MOD, "session %u: deferred set_qp failed: %s",
                         s->id, plh_enc_last_error(s->enc));
        }

        int status = PLH_OK;
        int used_dmabuf = 0;
        char err[128];
        struct plh_enc_frame_reply rep;
        run_encode_job(s, &f, &status, &used_dmabuf, err, sizeof err, &rep);

        pthread_mutex_lock(&s->mu);
        s->res_status = status;
        s->res_used_dmabuf = used_dmabuf;
        memcpy(s->res_err, err, sizeof s->res_err);
        s->res_rep = rep;
        s->worker_busy = 0;
        s->job_done = 1;
        uint64_t one = 1;
        ssize_t wr = write(s->done_efd, &one, sizeof one);
        (void)wr;
    }
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

static void on_job_done(int fd, uint32_t events, void *data)
{
    (void)events;
    struct enc_session *s = data;
    uint64_t cnt;
    while (read(fd, &cnt, sizeof cnt) == sizeof cnt) {}

    pthread_mutex_lock(&s->mu);
    if (!s->job_done) {
        pthread_mutex_unlock(&s->mu);
        return;
    }
    struct plh_msg_hdr req = s->req_hdr;
    int status = s->res_status;
    int used_dmabuf = s->res_used_dmabuf;
    char err[128];
    memcpy(err, s->res_err, sizeof err);
    struct plh_enc_frame_reply rep = s->res_rep;
    int dead = s->client_dead;
    s->job_done = 0;
    pthread_mutex_unlock(&s->mu);

    if (status == PLH_OK) {
        g_stats.frames_encoded++;
        if (used_dmabuf) g_stats.dmabuf_frames++;
        else g_stats.shm_frames++;
        g_stats.last_encode_ns = rep.encode_ns;
        g_stats.last_upload_ns = rep.upload_ns;
        g_stats.bytes_encoded += rep.size;
        g_stats.codec = (uint32_t)s->p.codec;
        g_stats.width = s->p.width;
        g_stats.height = s->p.height;
        g_stats.fps_num = s->p.fps_num;
        g_stats.fps_den = s->p.fps_den;
        g_stats.bitrate = s->cur_bitrate;
        g_stats.flags = (s->p.hdr10 ? PLH_ENC_STATS_F_HDR10 : 0u) |
                        (used_dmabuf ? PLH_ENC_STATS_F_DMABUF : 0u);
        snprintf(g_stats.backend, sizeof g_stats.backend, "%s", plh_enc_backend_name(s->enc));
    }

    if (dead) return;
    if (status == PLH_OK)
        plh_reply(s->client, &req, &rep, sizeof rep);
    else
        plh_reply_error(s->client, &req, status, "%s", err);
}

static void do_stats(struct plh_client *c, const struct plh_msg_hdr *h)
{
    plh_reply(c, h, &g_stats, sizeof g_stats);
}

static void do_caps(struct plh_client *c, const struct plh_msg_hdr *h)
{
    struct plh_enc_caps_reply r;
    memset(&r, 0, sizeof r);
    r.codecs = (g_caps.h264 ? 1u << PLH_ENC_CODEC_H264 : 0) |
               (g_caps.hevc ? 1u << PLH_ENC_CODEC_HEVC : 0) |
               (g_caps.av1  ? 1u << PLH_ENC_CODEC_AV1  : 0);
    r.h264_max_w = g_caps.h264_max_w; r.h264_max_h = g_caps.h264_max_h;
    r.hevc_max_w = g_caps.hevc_max_w; r.hevc_max_h = g_caps.hevc_max_h;
    r.av1_max_w  = g_caps.av1_max_w;  r.av1_max_h  = g_caps.av1_max_h;
    r.input_formats = (1u << PLH_FMT_NV12);
    if (g_caps.rgb_input)
        r.input_formats |= (1u << PLH_FMT_BGRA8) | (1u << PLH_FMT_BGRX8) |
                           (1u << PLH_FMT_RGBA8) | (1u << PLH_FMT_RGBX8);
    if (g_caps.hdr10) {
        r.input_formats |= (1u << PLH_FMT_P010);
        if (g_caps.rgb_input)
            r.input_formats |= (1u << PLH_FMT_RGBA10) | (1u << PLH_FMT_BGRA10);
    }
    snprintf(r.backend, sizeof r.backend, "%s", g_caps.name);
    snprintf(r.device, sizeof r.device, "%s", g_caps.device);
    plh_reply(c, h, &r, sizeof r);
}

static const char *enc_configured_backend(void)
{
    const char *b = getenv("PLH_ENC_BACKEND");
    if (!b || !b[0] || strcmp(b, "auto") == 0)
        return NULL;
    return b;
}

static void do_open(struct plh_client *c, const struct plh_msg_hdr *h, const struct plh_enc_open *o)
{
    struct enc_client *ec = get_client(c, 1);
    if (!ec) { plh_reply_error(c, h, PLH_E_NOMEM, "out of memory"); return; }
    int idx = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) if (!ec->s[i]) { idx = i; break; }
    if (idx < 0) { plh_reply_error(c, h, PLH_E_BUSY, "too many encode sessions"); return; }

    if (o->codec != PLH_ENC_CODEC_H264 && o->codec != PLH_ENC_CODEC_HEVC &&
        o->codec != PLH_ENC_CODEC_AV1) {
        plh_reply_error(c, h, PLH_E_INVAL, "unsupported codec %u", o->codec);
        return;
    }
    if (o->rc != PLH_ENC_RC_CQP && o->rc != PLH_ENC_RC_CBR && o->rc != PLH_ENC_RC_VBR) {
        plh_reply_error(c, h, PLH_E_INVAL, "invalid rate control mode %u", o->rc);
        return;
    }
    if (o->width < 16 || o->height < 16 || o->width > 16384 || o->height > 16384 ||
        !drm_of(o->in_format)) {
        plh_reply_error(c, h, PLH_E_INVAL, "invalid parameters (%ux%u, format %u)",
                        o->width, o->height, o->in_format);
        return;
    }
    if (o->qp_i > 51 || o->qp_p > 51 || o->min_qp > 51 || o->max_qp > 51 ||
        (o->min_qp && o->max_qp && o->min_qp > o->max_qp)) {
        plh_reply_error(c, h, PLH_E_INVAL, "invalid QP parameters (%u/%u, range %u..%u)",
                        o->qp_i, o->qp_p, o->min_qp, o->max_qp);
        return;
    }
    if (o->fps_num > 65535 || o->fps_den > 65535) {
        plh_reply_error(c, h, PLH_E_INVAL, "invalid frame rate (%u/%u)", o->fps_num, o->fps_den);
        return;
    }

    struct enc_session *s = calloc(1, sizeof *s);
    if (!s) { plh_reply_error(c, h, PLH_E_NOMEM, "out of memory"); return; }
    s->client = c;
    s->done_efd = -1;
    s->extradata_len = -1;

    plh_enc_params *p = &s->p;
    p->codec = o->codec == PLH_ENC_CODEC_HEVC ? PLH_CODEC_HEVC :
               o->codec == PLH_ENC_CODEC_AV1  ? PLH_CODEC_AV1  : PLH_CODEC_H264;
    p->profile = (int)o->profile;
    p->width = o->width; p->height = o->height;
    p->fps_num = o->fps_num ? o->fps_num : 60; p->fps_den = o->fps_den ? o->fps_den : 1;
    p->rc = o->rc == PLH_ENC_RC_CQP ? PLH_RC_CQP : o->rc == PLH_ENC_RC_VBR ? PLH_RC_VBR : PLH_RC_CBR;
    p->bitrate = o->bitrate; p->peak_bitrate = o->peak_bitrate; p->vbv_size = o->vbv_size;
    p->qp_i = o->qp_i; p->qp_p = o->qp_p; p->min_qp = o->min_qp; p->max_qp = o->max_qp;
    p->idr_period = o->idr_period;
    p->quality = o->quality;
    p->full_range = (int)o->full_range;
    p->hdr10 = ((o->flags & PLH_ENC_OPEN_F_HDR10) != 0) ||
               o->profile == PLH_PROFILE_HEVC_MAIN10 ||
               o->in_format == PLH_FMT_P010 ||
               o->in_format == PLH_FMT_RGBA10 ||
               o->in_format == PLH_FMT_BGRA10;

    char err[256];
    s->enc = plh_enc_create(enc_configured_backend(), NULL, p, err, sizeof err);
    if (!s->enc) { destroy_session(s); plh_reply_error(c, h, PLH_E_INVAL, "%s", err); return; }

    s->extradata_len = plh_enc_get_extradata(s->enc, s->extradata, sizeof s->extradata);

    s->cur_bitrate = p->bitrate ? p->bitrate : (p->rc != PLH_RC_CQP ? 20000000u : 0u);
    s->cur_peak_bitrate = (p->peak_bitrate && p->peak_bitrate >= s->cur_bitrate)
                          ? p->peak_bitrate : s->cur_bitrate;

    s->in_format = o->in_format;
    s->in_slot_count = o->in_slot_count ? (o->in_slot_count > 4 ? 4 : o->in_slot_count) : 2;
    uint32_t bpp = o->in_format == PLH_FMT_NV12 ? 1u : o->in_format == PLH_FMT_P010 ? 2u : 4u;
    s->in_stride = (o->width * bpp + 255u) & ~255u;
    uint64_t slot = (uint64_t)s->in_stride * o->height;
    if (is_semiplanar(o->in_format)) slot += (uint64_t)s->in_stride * ((o->height + 1u) / 2u);
    /* a slot can also receive BGRA at this size (texture readback) */
    uint64_t slot_rgb = (uint64_t)((o->width * 4u + 255u) & ~255u) * o->height;
    if (slot_rgb > slot) slot = slot_rgb;
    s->in_slot_size = (slot + 4095) & ~4095ull;
    s->in_offset = 4096;
    s->out_offset = s->in_offset + s->in_slot_size * s->in_slot_count;
    uint64_t aw = (o->width + 15u) & ~15u;
    uint64_t ah = (o->height + 15u) & ~15u;
    uint64_t out_raw = p->hdr10 ? (aw * ah * 2 + 65536) : (aw * ah * 3 / 2 + 65536);
    s->out_size = (out_raw + 4095) & ~4095ull;
    if (plh_shm_create(&s->shm, "enc", s->out_offset + s->out_size) < 0) {
        destroy_session(s);
        plh_reply_error(c, h, PLH_E_IO, "shm");
        return;
    }
    struct plh_enc_shm_header *sh = s->shm.map;
    sh->magic = PLH_ENC_SHM_MAGIC; sh->version = 1;
    sh->width = o->width; sh->height = o->height; sh->in_format = o->in_format;
    sh->in_slot_count = s->in_slot_count;
    sh->in_offset = s->in_offset; sh->in_slot_size = s->in_slot_size;
    sh->out_offset = s->out_offset; sh->out_size = s->out_size;

    if (pthread_mutex_init(&s->mu, NULL) != 0) {
        destroy_session(s);
        plh_reply_error(c, h, PLH_E_NOMEM, "mutex init failed");
        return;
    }
    if (pthread_cond_init(&s->cv, NULL) != 0) {
        pthread_mutex_destroy(&s->mu);
        destroy_session(s);
        plh_reply_error(c, h, PLH_E_NOMEM, "cond init failed");
        return;
    }
    s->sync_init = 1;

    s->done_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (s->done_efd < 0) {
        destroy_session(s);
        plh_reply_error(c, h, PLH_E_IO, "eventfd failed");
        return;
    }
    if (plh_loop_add_fd(s->done_efd, EPOLLIN, on_job_done, s) < 0) {
        destroy_session(s);
        plh_reply_error(c, h, PLH_E_IO, "loop add eventfd failed");
        return;
    }
    s->done_efd_added = 1;

    uint32_t id = next_session_id++;
    if (!id) id = next_session_id++;
    s->id = id;

    if (pthread_create(&s->worker, NULL, enc_worker_main, s) != 0) {
        destroy_session(s);
        plh_reply_error(c, h, PLH_E_IO, "encode worker thread failed");
        return;
    }
    s->worker_started = 1;
    ec->s[idx] = s;
    s->active_counted = 1;

    g_stats.active_sessions++;
    g_stats.codec = o->codec;
    g_stats.width = p->width;
    g_stats.height = p->height;
    g_stats.fps_num = p->fps_num;
    g_stats.fps_den = p->fps_den;
    g_stats.bitrate = s->cur_bitrate;
    g_stats.flags = p->hdr10 ? PLH_ENC_STATS_F_HDR10 : 0u;
    snprintf(g_stats.backend, sizeof g_stats.backend, "%s", plh_enc_backend_name(s->enc));

    struct plh_enc_open_reply r;
    memset(&r, 0, sizeof r);
    r.session_id = s->id;
    r.in_slot_count = s->in_slot_count;
    r.in_stride = s->in_stride;
    r.in_offset = s->in_offset;
    r.in_slot_size = s->in_slot_size;
    r.out_offset = s->out_offset;
    r.out_size = s->out_size;
    r.shm_size = s->shm.size;
    snprintf(r.shm_name, sizeof r.shm_name, "%s", s->shm.name);
    snprintf(r.backend, sizeof r.backend, "%s", plh_enc_backend_name(s->enc));
    const char *cname = p->codec == PLH_CODEC_HEVC ? "hevc" :
                        p->codec == PLH_CODEC_AV1  ? "av1"  : "h264";
    PLH_INFO(MOD, "session %u: %s%s %ux%u @%u/%u rc=%u %u bit/s, input fmt %u, client %u",
             s->id, cname, p->hdr10 ? "-hdr10" : "", p->width, p->height,
             p->fps_num, p->fps_den, o->rc, p->bitrate, o->in_format, plh_client_id(c));
    plh_reply(c, h, &r, sizeof r);
}

static void do_frame(struct plh_client *c, const struct plh_msg_hdr *h, const struct plh_enc_frame *f)
{
    struct enc_session **ps = find(c, f->session_id);
    if (!ps) { plh_reply_error(c, h, PLH_E_NOENT, "unknown session %u", f->session_id); return; }
    struct enc_session *s = *ps;

    if (f->source == PLH_ENC_SRC_SLOT) {
        if (f->slot >= s->in_slot_count || f->width != s->p.width || f->height != s->p.height) {
            plh_reply_error(c, h, PLH_E_INVAL, "invalid slot %u / size %ux%u (session %ux%u)",
                            f->slot, f->width, f->height, s->p.width, s->p.height);
            return;
        }
        uint32_t fourcc = drm_of(f->format);
        int semiplanar = is_semiplanar(f->format);
        uint32_t min_stride = f->format == PLH_FMT_NV12 ? ((f->width + 1u) & ~1u) :
                              f->format == PLH_FMT_P010 ? (((f->width + 1u) & ~1u) * 2u) :
                                                          f->width * 4u;
        if (!fourcc || f->stride < min_stride || (uint64_t)f->stride > UINT64_MAX / f->height) {
            plh_reply_error(c, h, PLH_E_INVAL, "invalid format or stride");
            return;
        }
        uint64_t y_size = (uint64_t)f->stride * f->height;
        if (semiplanar) {
            uint64_t uv_rows = ((uint64_t)f->height + 1u) / 2u;
            uint64_t uv_size = (uint64_t)f->stride * uv_rows;
            if (f->uv_offset < y_size || f->uv_offset > s->in_slot_size ||
                uv_size > s->in_slot_size - f->uv_offset) {
                plh_reply_error(c, h, PLH_E_INVAL, "invalid format or stride");
                return;
            }
        } else if (y_size > s->in_slot_size) {
            plh_reply_error(c, h, PLH_E_INVAL, "invalid format or stride");
            return;
        }
    } else if (f->source != PLH_ENC_SRC_CAPTURE) {
        plh_reply_error(c, h, PLH_E_INVAL, "unknown frame source %u", f->source);
        return;
    }

    pthread_mutex_lock(&s->mu);
    if (s->job_pending || s->worker_busy || s->job_done) {
        pthread_mutex_unlock(&s->mu);
        plh_reply_error(c, h, PLH_E_BUSY, "encode job already in flight");
        return;
    }
    s->req_hdr = *h;
    s->req_frame = *f;
    s->job_pending = 1;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
}

static void apply_reconfig_req(struct plh_client *c, const struct plh_msg_hdr *h,
                               uint32_t session_id, uint32_t flags,
                               uint32_t bitrate, uint32_t peak_bitrate,
                               uint32_t fps_num, uint32_t fps_den,
                               uint32_t qp_i, uint32_t qp_p)
{
    struct enc_session **ps = find(c, session_id);
    if (!ps) { plh_reply_error(c, h, PLH_E_NOENT, "unknown session %u", session_id); return; }
    struct enc_session *s = *ps;

    uint32_t new_br = 0, new_peak = 0;
    if (flags & PLH_ENC_RECFG_BITRATE) {
        if (s->p.rc == PLH_RC_CQP) {
            plh_reply_error(c, h, PLH_E_INVAL, "cannot set bitrate in CQP mode");
            return;
        }
        new_br = bitrate ? bitrate : s->cur_bitrate;
        new_peak = peak_bitrate ? peak_bitrate : s->cur_peak_bitrate;
        if (!new_br) {
            plh_reply_error(c, h, PLH_E_INVAL, "bitrate must be non-zero");
            return;
        }
        if (new_peak < new_br) new_peak = new_br;
    }
    if (flags & PLH_ENC_RECFG_FPS) {
        if (fps_num < 1 || fps_num > 65535 || fps_den < 1 || fps_den > 65535) {
            plh_reply_error(c, h, PLH_E_INVAL, "invalid frame rate (%u/%u)", fps_num, fps_den);
            return;
        }
    }
    if (flags & PLH_ENC_RECFG_QP) {
        if (qp_i > 51 || qp_p > 51) {
            plh_reply_error(c, h, PLH_E_INVAL, "invalid QP (%u/%u)", qp_i, qp_p);
            return;
        }
    }

    if (!flags) {
        plh_reply(c, h, NULL, 0);
        return;
    }

    pthread_mutex_lock(&s->mu);
    if (!s->job_pending && !s->worker_busy) {
        int err = 0;
        if ((flags & PLH_ENC_RECFG_BITRATE) && plh_enc_set_bitrate(s->enc, new_br, new_peak))
            err = 1;
        if (!err && (flags & PLH_ENC_RECFG_FPS) && plh_enc_set_fps(s->enc, fps_num, fps_den))
            err = 1;
        if (!err && (flags & PLH_ENC_RECFG_QP) && plh_enc_set_qp(s->enc, qp_i, qp_p))
            err = 1;
        if (err) {
            char msg[128];
            snprintf(msg, sizeof msg, "%s", plh_enc_last_error(s->enc));
            pthread_mutex_unlock(&s->mu);
            plh_reply_error(c, h, PLH_E_INVAL, "%s", msg);
            return;
        }
        if (flags & PLH_ENC_RECFG_BITRATE) {
            s->cur_bitrate = new_br;
            s->cur_peak_bitrate = new_peak;
        }
        if (flags & PLH_ENC_RECFG_FPS) {
            s->p.fps_num = fps_num;
            s->p.fps_den = fps_den;
        }
        if (flags & (PLH_ENC_RECFG_FPS | PLH_ENC_RECFG_QP))
            s->extradata_len = plh_enc_get_extradata(s->enc, s->extradata, sizeof s->extradata);
        pthread_mutex_unlock(&s->mu);
    } else {
        s->recfg_pending = 1;
        s->recfg_flags |= flags;
        if (flags & PLH_ENC_RECFG_BITRATE) {
            s->recfg_br = new_br;
            s->recfg_peak = new_peak;
            s->cur_bitrate = new_br;
            s->cur_peak_bitrate = new_peak;
        }
        if (flags & PLH_ENC_RECFG_FPS) {
            s->recfg_fps_n = fps_num;
            s->recfg_fps_d = fps_den;
            s->p.fps_num = fps_num;
            s->p.fps_den = fps_den;
        }
        if (flags & PLH_ENC_RECFG_QP) {
            if (qp_i) s->recfg_qp_i = qp_i;
            if (qp_p) s->recfg_qp_p = qp_p;
        }
        pthread_mutex_unlock(&s->mu);
    }
    if (flags & PLH_ENC_RECFG_BITRATE)
        g_stats.bitrate = new_br;
    if (flags & PLH_ENC_RECFG_FPS) {
        g_stats.fps_num = fps_num;
        g_stats.fps_den = fps_den;
    }
    plh_reply(c, h, NULL, 0);
}

static void do_reconfig(struct plh_client *c, const struct plh_msg_hdr *h, const struct plh_enc_reconfig *r)
{
    uint32_t flags = (r->bitrate || r->peak_bitrate) ? PLH_ENC_RECFG_BITRATE : 0;
    apply_reconfig_req(c, h, r->session_id, flags, r->bitrate, r->peak_bitrate, 0, 0, 0, 0);
}

static void do_reconfig_ex(struct plh_client *c, const struct plh_msg_hdr *h, const struct plh_enc_reconfig_ex *r)
{
    apply_reconfig_req(c, h, r->session_id, r->flags, r->bitrate, r->peak_bitrate,
                       r->fps_num, r->fps_den, r->qp_i, r->qp_p);
}

static void do_extradata(struct plh_client *c, const struct plh_msg_hdr *h, const struct plh_enc_session_ref *r)
{
    struct enc_session **ps = find(c, r->session_id);
    if (!ps) { plh_reply_error(c, h, PLH_E_NOENT, "unknown session %u", r->session_id); return; }
    struct enc_session *s = *ps;

    uint8_t buf[512];
    int len;
    pthread_mutex_lock(&s->mu);
    if (!s->job_pending && !s->worker_busy)
        s->extradata_len = plh_enc_get_extradata(s->enc, s->extradata, sizeof s->extradata);
    len = s->extradata_len;
    if (len > 0 && (size_t)len <= sizeof buf)
        memcpy(buf, s->extradata, (size_t)len);
    pthread_mutex_unlock(&s->mu);

    if (len < 0) {
        plh_reply_error(c, h, PLH_E_IO, "extradata unavailable");
        return;
    }
    plh_reply(c, h, buf, (uint32_t)len);
}

static void handle(struct plh_client *c, const struct plh_msg_hdr *h, const void *p)
{
    switch (h->type) {
    case PLH_MSG_ENC_CAPS:
        do_caps(c, h);
        return;
    case PLH_MSG_ENC_OPEN:
        if (h->size < sizeof(struct plh_enc_open)) break;
        do_open(c, h, p);
        return;
    case PLH_MSG_ENC_FRAME:
        if (h->size < sizeof(struct plh_enc_frame)) break;
        do_frame(c, h, p);
        return;
    case PLH_MSG_ENC_RECONFIG:
        if (h->size < sizeof(struct plh_enc_reconfig)) break;
        do_reconfig(c, h, p);
        return;
    case PLH_MSG_ENC_RECONFIG_EX:
        if (h->size < sizeof(struct plh_enc_reconfig_ex)) break;
        do_reconfig_ex(c, h, p);
        return;
    case PLH_MSG_ENC_EXTRADATA:
        if (h->size < sizeof(struct plh_enc_session_ref)) break;
        do_extradata(c, h, p);
        return;
    case PLH_MSG_ENC_STATS:
        do_stats(c, h);
        return;
    case PLH_MSG_ENC_CLOSE: {
        if (h->size < sizeof(struct plh_enc_session_ref)) break;
        const struct plh_enc_session_ref *r = p;
        struct enc_session **ps = find(c, r->session_id);
        if (!ps) { plh_reply_error(c, h, PLH_E_NOENT, "unknown session %u", r->session_id); return; }
        destroy_session(*ps);
        *ps = NULL;
        plh_reply(c, h, NULL, 0);
        return;
    }
    default:
        if (h->seq) plh_reply_error(c, h, PLH_E_UNKNOWN, "unknown encode message 0x%04x", h->type);
        return;
    }
    if (h->seq) plh_reply_error(c, h, PLH_E_PROTO, "payload too short");
}

static void client_gone(struct plh_client *c)
{
    struct enc_client *ec = get_client(c, 0);
    if (!ec) return;
    for (int i = 0; i < MAX_SESSIONS; i++) destroy_session(ec->s[i]);
    free(ec);
    plh_client_set_data(c, PLH_SVC_ENCODE, NULL);
}

static int init(void)
{
    const char *be = enc_configured_backend();
    if (plh_enc_query_caps(be, NULL, &g_caps)) {
        PLH_WARN(MOD, "no encoding backend available%s%s", be ? " for " : "", be ? be : "");
        return -1;
    }
    memset(&g_stats, 0, sizeof g_stats);
    snprintf(g_stats.backend, sizeof g_stats.backend, "%s", g_caps.name);
    PLH_INFO(MOD, "backend %s: %s (h264 %d max %ux%u, hevc %d max %ux%u, av1 %d max %ux%u, hdr10 %d)",
             g_caps.name, g_caps.device,
             g_caps.h264, g_caps.h264_max_w, g_caps.h264_max_h,
             g_caps.hevc, g_caps.hevc_max_w, g_caps.hevc_max_h,
             g_caps.av1, g_caps.av1_max_w, g_caps.av1_max_h,
             g_caps.hdr10);
    return 0;
}

static const struct plh_service enc_svc = {
    .name = "encode", .id = PLH_SVC_ENCODE, .init = init, .handle = handle, .client_gone = client_gone,
};
PLH_SERVICE_REGISTER(enc_svc)
