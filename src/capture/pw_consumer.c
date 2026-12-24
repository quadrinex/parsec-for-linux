/* pw_consumer.c — PipeWire consumer integrated into the daemon epoll loop. Owner: capture.
 * Supports MemFd/MemPtr SHM copy, optional DMA-BUF zero-copy handoff (PLH_CAP_DMABUF=1),
 * and incremental capture damage rects via SPA_META_VideoDamage. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/drm_fourcc.h>

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/type-info.h>
#include <spa/buffer/meta.h>
#include <spa/debug/types.h>
#include <spa/utils/result.h>

#include "pw_consumer.h"

#define MOD "pipewire"
#define CURSOR_META_SIZE(w, h) (sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + (w) * (h) * 4)
#define DAMAGE_MAX_RECTS 64

/* PipeWire context: shared only for the session daemon (-1); portal remote fds are never cached. */
struct pw_conn {
    int                is_session;
    int                dead;
    struct pw_context *ctx;
    struct pw_core    *core;
    struct spa_hook    core_listener;
    int                refs;
};

static struct pw_loop *loop;
static int loop_fd = -1;
static struct pw_conn *session_conn;

struct cap_pw {
    struct cap_stream *s;
    struct pw_conn    *conn;
    struct pw_stream  *stream;
    struct spa_hook    listener;
    struct spa_video_info_raw fmt;
    uint64_t           modifier;
    uint32_t           fps;
    int                want_dmabuf;
    int                want_hdr;
    int                have_fmt;
    uint64_t           frames;
    int                warned_size;
    uint8_t            slot_zeroed[PLH_CAP_MAX_SLOTS];
};

static int cap_dmabuf_enabled(void)
{
    const char *e = getenv("PLH_CAP_DMABUF");
    return e && *e == '1';
}

static int pw_hdr_enabled(void)
{
    const char *e = getenv("PLH_CAP_HDR");
    return e && strcmp(e, "1") == 0;
}

static uint32_t spa_fmt_to_drm_fourcc(uint32_t fmt)
{
    switch (fmt) {
    case SPA_VIDEO_FORMAT_BGRA:       return DRM_FORMAT_ARGB8888;
    case SPA_VIDEO_FORMAT_BGRx:       return DRM_FORMAT_XRGB8888;
    case SPA_VIDEO_FORMAT_RGBA:       return DRM_FORMAT_ABGR8888;
    case SPA_VIDEO_FORMAT_RGBx:       return DRM_FORMAT_XBGR8888;
    case SPA_VIDEO_FORMAT_NV12:       return DRM_FORMAT_NV12;
#ifdef DRM_FORMAT_ABGR2101010
    case SPA_VIDEO_FORMAT_ABGR_210LE: return DRM_FORMAT_ABGR2101010;
#endif
#ifdef DRM_FORMAT_ARGB2101010
    case SPA_VIDEO_FORMAT_ARGB_210LE: return DRM_FORMAT_ARGB2101010;
#endif
#ifdef DRM_FORMAT_XBGR2101010
    case SPA_VIDEO_FORMAT_xBGR_210LE: return DRM_FORMAT_XBGR2101010;
#endif
#ifdef DRM_FORMAT_XRGB2101010
    case SPA_VIDEO_FORMAT_xRGB_210LE: return DRM_FORMAT_XRGB2101010;
#endif
#ifdef DRM_FORMAT_P010
    case SPA_VIDEO_FORMAT_P010_10LE:  return DRM_FORMAT_P010;
#endif
    default:                          return 0;
    }
}

static int spa_fmt_is_p010(uint32_t fmt)
{
    return fmt == SPA_VIDEO_FORMAT_P010_10LE;
}

static const struct spa_pod *build_enum_format_pod(struct spa_pod_builder *b, uint32_t w, uint32_t h, uint32_t fps,
                                                   int with_modifier, int fixated, uint64_t fix_mod, int want_hdr)
{
    struct spa_pod_frame f[2];
    spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    if (want_hdr) {
        spa_pod_builder_add(b,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(10,
                SPA_VIDEO_FORMAT_ABGR_210LE,
                SPA_VIDEO_FORMAT_ABGR_210LE,
                SPA_VIDEO_FORMAT_ARGB_210LE,
                SPA_VIDEO_FORMAT_xBGR_210LE,
                SPA_VIDEO_FORMAT_xRGB_210LE,
                SPA_VIDEO_FORMAT_P010_10LE,
                SPA_VIDEO_FORMAT_BGRA,
                SPA_VIDEO_FORMAT_BGRx,
                SPA_VIDEO_FORMAT_RGBA,
                SPA_VIDEO_FORMAT_RGBx),
            0);
    } else {
        spa_pod_builder_add(b,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5,
                SPA_VIDEO_FORMAT_BGRA,
                SPA_VIDEO_FORMAT_BGRA,
                SPA_VIDEO_FORMAT_BGRx,
                SPA_VIDEO_FORMAT_RGBA,
                SPA_VIDEO_FORMAT_RGBx),
            0);
    }
    if (with_modifier) {
        if (fixated) {
            spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
            spa_pod_builder_long(b, (int64_t)fix_mod);
        } else {
            spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
            spa_pod_builder_push_choice(b, &f[1], SPA_CHOICE_Enum, 0);
            spa_pod_builder_long(b, (int64_t)DRM_FORMAT_MOD_LINEAR); /* default/preferred */
            spa_pod_builder_long(b, (int64_t)DRM_FORMAT_MOD_LINEAR);
            spa_pod_builder_long(b, (int64_t)DRM_FORMAT_MOD_INVALID);
            spa_pod_builder_pop(b, &f[1]);
        }
    }
    spa_pod_builder_add(b,
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(w, h),
                                                              &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(8192, 8192)),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&SPA_FRACTION(0, 1)),
        SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(fps, 1), &SPA_FRACTION(1, 1),
                                                                     &SPA_FRACTION(fps, 1)),
        0);
    return spa_pod_builder_pop(b, &f[0]);
}

static void loop_cb(int fd, uint32_t ev, void *d)
{
    (void)fd; (void)ev; (void)d;
    pw_loop_enter(loop);
    pw_loop_iterate(loop, 0);
    pw_loop_leave(loop);
}

static int ensure_loop(void)
{
    if (loop) return 0;
    pw_init(NULL, NULL);
    loop = pw_loop_new(NULL);
    if (!loop) return -1;
    loop_fd = pw_loop_get_fd(loop);
    if (plh_loop_add_fd(loop_fd, EPOLLIN, loop_cb, NULL) < 0) {
        pw_loop_destroy(loop);
        loop = NULL;
        loop_fd = -1;
        return -1;
    }
    return 0;
}

static void core_error(void *d, uint32_t id, int seq, int res, const char *msg)
{
    struct pw_conn *c = d;
    PLH_WARN(MOD, "core error id %u seq %d: %s (%s)", id, seq, msg, spa_strerror(res));
    if (id == PW_ID_CORE && (res == -EPIPE || res == -ECONNRESET || res == -ESHUTDOWN)) {
        c->dead = 1;
        if (session_conn == c) session_conn = NULL;
    }
}
static const struct pw_core_events core_events = { PW_VERSION_CORE_EVENTS, .error = core_error };

static struct pw_conn *conn_get(int fd)
{
    if (fd < 0 && session_conn && !session_conn->dead) {
        session_conn->refs++;
        return session_conn;
    }
    struct pw_conn *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->is_session = (fd < 0);
    c->ctx = pw_context_new(loop, NULL, 0);
    if (!c->ctx) { free(c); return NULL; }
    if (fd >= 0) {
        /* pw_context_connect_fd takes ownership of the fd: give it a CLOEXEC duplicate */
        int dfd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (dfd < 0) {
            PLH_ERR(MOD, "cannot duplicate PipeWire remote fd: %s", strerror(errno));
            pw_context_destroy(c->ctx);
            free(c);
            return NULL;
        }
        c->core = pw_context_connect_fd(c->ctx, dfd, NULL, 0);
    } else {
        c->core = pw_context_connect(c->ctx, NULL, 0);
    }
    if (!c->core) {
        PLH_ERR(MOD, "cannot connect to PipeWire");
        pw_context_destroy(c->ctx);
        free(c);
        return NULL;
    }
    pw_core_add_listener(c->core, &c->core_listener, &core_events, c);
    c->refs = 1;
    if (c->is_session) session_conn = c;
    return c;
}

static void conn_put(struct pw_conn *c)
{
    if (!c) return;
    if (--c->refs > 0) return;
    if (session_conn == c) session_conn = NULL;
    spa_hook_remove(&c->core_listener);
    pw_core_disconnect(c->core);
    pw_context_destroy(c->ctx);
    free(c);
}

/* ---------------------------------------------------------------- stream */
static void on_state(void *d, enum pw_stream_state old, enum pw_stream_state st, const char *err)
{
    struct cap_pw *p = d;
    PLH_INFO(MOD, "stream %u: %s%s%s", p->s->id, pw_stream_state_as_string(st), err ? ": " : "", err ? err : "");
    if (st == PW_STREAM_STATE_STREAMING) cap_stream_state(p->s, PLH_CAP_STATE_STREAMING, 0, "pipewire");
    else if (st == PW_STREAM_STATE_PAUSED && old == PW_STREAM_STATE_STREAMING) cap_stream_state(p->s, PLH_CAP_STATE_PAUSED, 0, "pipewire");
    else if (st == PW_STREAM_STATE_ERROR) cap_stream_state(p->s, PLH_CAP_STATE_ERROR, PLH_E_IO, err);
    else if (st == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_CONNECTING) cap_stream_state(p->s, PLH_CAP_STATE_CLOSED, 0, "pipewire");
}

static void on_param_changed(void *d, uint32_t id, const struct spa_pod *param)
{
    struct cap_pw *p = d;
    if (id != SPA_PARAM_Format || !param) return;
    uint32_t mt, mst;
    if (spa_format_parse(param, &mt, &mst) < 0 || mt != SPA_MEDIA_TYPE_video || mst != SPA_MEDIA_SUBTYPE_raw) return;
    memset(&p->fmt, 0, sizeof p->fmt);
    spa_format_video_raw_parse(param, &p->fmt);
    if (p->fmt.flags & SPA_VIDEO_FLAG_MODIFIER)
        p->modifier = p->fmt.modifier;
    else
        p->modifier = DRM_FORMAT_MOD_INVALID;

    if (p->want_dmabuf && (p->fmt.flags & SPA_VIDEO_FLAG_MODIFIER_FIXATION_REQUIRED)) {
        uint8_t fbuf[2048];
        struct spa_pod_builder fb = SPA_POD_BUILDER_INIT(fbuf, sizeof fbuf);
        const struct spa_pod *fparams[2];
        fparams[0] = build_enum_format_pod(&fb, p->s->width, p->s->height, p->fps, 1, 1, p->modifier, p->want_hdr);
        fparams[1] = build_enum_format_pod(&fb, p->s->width, p->s->height, p->fps, 0, 0, 0, p->want_hdr);
        pw_stream_update_params(p->stream, fparams, 2);
        return;
    }

    p->have_fmt = 1;
    PLH_INFO(MOD, "stream %u: format %s %ux%u, %u/%u fps, modifier 0x%llx%s%s", p->s->id,
             spa_debug_type_find_short_name(spa_type_video_format, p->fmt.format), p->fmt.size.width,
             p->fmt.size.height, p->fmt.max_framerate.num, p->fmt.max_framerate.denom,
             (unsigned long long)p->modifier, p->want_dmabuf ? " (dmabuf enabled)" : "",
             p->want_hdr ? " (hdr enabled)" : "");

    uint8_t buf[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    const struct spa_pod *params[4];
    uint32_t data_types = (1u << SPA_DATA_MemFd) | (1u << SPA_DATA_MemPtr);
    if (p->want_dmabuf)
        data_types |= (1u << SPA_DATA_DmaBuf);
    if (p->want_dmabuf) {
        params[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 16),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_CHOICE_RANGE_Int(1, 1, 4),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((int32_t)data_types));
    } else {
        params[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 16),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((int32_t)data_types));
    }
    params[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    params[2] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
        SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(CURSOR_META_SIZE(64, 64), CURSOR_META_SIZE(1, 1), CURSOR_META_SIZE(256, 256)));
    params[3] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoDamage),
        SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(
            (int32_t)(sizeof(struct spa_meta_region) * DAMAGE_MAX_RECTS),
            (int32_t)sizeof(struct spa_meta_region),
            (int32_t)(sizeof(struct spa_meta_region) * DAMAGE_MAX_RECTS)));
    pw_stream_update_params(p->stream, params, 4);
}

static void copy_cursor(struct cap_pw *p, struct spa_buffer *b)
{
    struct spa_meta *meta = spa_buffer_find_meta(b, SPA_META_Cursor);
    if (!meta || !meta->data || meta->size < sizeof(struct spa_meta_cursor)) return;
    struct spa_meta_cursor *mc = meta->data;
    struct cap_stream *s = p->s;
    if (!spa_meta_cursor_is_valid(mc)) {
        /* id 0: KWin has no cursor on this output (pointer elsewhere or hidden): tell the client, keep the last position */
        cap_stream_cursor(s, 0, s->last_cursor.x, s->last_cursor.y, NULL, 0, 0, 0,
                          s->last_cursor.hot_x, s->last_cursor.hot_y);
        return;
    }
    const uint8_t *bits = NULL;
    uint32_t w = 0, h = 0, stride = 0;
    static uint8_t conv[256 * 256 * 4];
    if (mc->bitmap_offset >= sizeof *mc && mc->bitmap_offset <= meta->size &&
        meta->size - mc->bitmap_offset >= sizeof(struct spa_meta_bitmap)) {
        struct spa_meta_bitmap *bm = SPA_PTROFF(mc, mc->bitmap_offset, struct spa_meta_bitmap);
        int fmt_ok = (bm->format == SPA_VIDEO_FORMAT_BGRA || bm->format == SPA_VIDEO_FORMAT_BGRx ||
                      bm->format == SPA_VIDEO_FORMAT_RGBA || bm->format == SPA_VIDEO_FORMAT_RGBx);
        if (fmt_ok && bm->offset >= sizeof *bm && bm->size.width && bm->size.height) {
            w = bm->size.width; h = bm->size.height;
            if (w > 256) w = 256;
            if (h > 256) h = 256;
            uint64_t bm_avail = meta->size - mc->bitmap_offset;
            if (bm->stride >= (int32_t)(w * 4) && bm->offset <= bm_avail) {
                uint32_t bstride = (uint32_t)bm->stride;
                uint64_t need = (uint64_t)(h - 1) * bstride + (uint64_t)w * 4;
                if (need <= bm_avail - bm->offset) {
                    const uint8_t *src = SPA_PTROFF(bm, bm->offset, const uint8_t);
                    /* to BGRA: RGBA/RGBx -> swap R/B */
                    int swap = bm->format == SPA_VIDEO_FORMAT_RGBA || bm->format == SPA_VIDEO_FORMAT_RGBx;
                    int noalpha = bm->format == SPA_VIDEO_FORMAT_BGRx || bm->format == SPA_VIDEO_FORMAT_RGBx;
                    for (uint32_t y = 0; y < h; y++)
                        for (uint32_t x = 0; x < w; x++) {
                            const uint8_t *sp = src + (size_t)y * bstride + x * 4;
                            uint8_t *dp = conv + ((size_t)y * w + x) * 4;
                            dp[0] = swap ? sp[2] : sp[0]; dp[1] = sp[1]; dp[2] = swap ? sp[0] : sp[2];
                            dp[3] = noalpha ? 255 : sp[3];
                            /* KWin cursor bitmaps are premultiplied (colour <= alpha, e.g. 226,226,226,229); the bridge contract
                             * and DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR are straight alpha. */
                            if (!noalpha && dp[3] && dp[3] < 255)
                                for (int k = 0; k < 3; k++) { unsigned v = (dp[k] * 255u + dp[3] / 2) / dp[3]; dp[k] = v > 255 ? 255 : (uint8_t)v; }
                        }
                    bits = conv;
                    stride = w * 4;
                }
            }
        }
    }
    /* SPA cursor meta: position is where the pointer (hotspot) is in the stream image; the bitmap's top-left is
     * position - hotspot. The bridge event carries the hotspot position (x, y) and hot_x/hot_y. */
    int32_t x = mc->position.x, y = mc->position.y;
    if (bits) cap_stream_cursor(s, 1, x, y, bits, w, h, stride, mc->hotspot.x, mc->hotspot.y);
    else cap_stream_cursor(s, 1, x, y, NULL, 0, 0, 0, mc->hotspot.x, mc->hotspot.y);
}

static uint8_t clamp_u8(int32_t v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

static void copy_p010_to_bgra(uint8_t *dst, uint32_t dstride,
                              const uint8_t *y_plane, uint32_t y_stride,
                              const uint8_t *uv_plane, uint32_t uv_stride,
                              uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h; y++) {
        const uint16_t *yr = (const uint16_t *)(y_plane + (size_t)y * y_stride);
        const uint16_t *uvr = (const uint16_t *)(uv_plane + (size_t)(y >> 1) * uv_stride);
        uint32_t *dr = (uint32_t *)(dst + (size_t)y * dstride);
        for (uint32_t x = 0; x < w; x++) {
            /* P010 stores 10-bit samples in the MSB (bits 15..6); top 8 bits are val >> 8. */
            int32_t Y = (int32_t)(yr[x] >> 8) - 16;
            uint32_t cx = (x & ~1u);
            int32_t U = (int32_t)(uvr[cx] >> 8) - 128;
            int32_t V = (int32_t)(uvr[cx + 1] >> 8) - 128;
            /* BT.709 limited-range integer approximation */
            int32_t c = 298 * Y;
            uint32_t r = clamp_u8((c + 459 * V + 128) >> 8);
            uint32_t g = clamp_u8((c - 55 * U - 136 * V + 128) >> 8);
            uint32_t b = clamp_u8((c + 541 * U + 128) >> 8);
            dr[x] = 0xff000000u | (r << 16) | (g << 8) | b;
        }
    }
}

static void copy_pixels_bgra(uint8_t *dst, uint32_t dstride, const uint8_t *src, uint32_t sstride,
                             uint32_t w, uint32_t h, uint32_t spa_fmt)
{
    /* 10-bit packed RGB (2:10:10:10 little-endian) down-converted to 8-bit BGRA */
    if (spa_fmt == SPA_VIDEO_FORMAT_ARGB_210LE || spa_fmt == SPA_VIDEO_FORMAT_xRGB_210LE ||
        spa_fmt == SPA_VIDEO_FORMAT_ABGR_210LE || spa_fmt == SPA_VIDEO_FORMAT_xBGR_210LE) {
        int bgr_order = (spa_fmt == SPA_VIDEO_FORMAT_ABGR_210LE || spa_fmt == SPA_VIDEO_FORMAT_xBGR_210LE);
        int fill_alpha = (spa_fmt == SPA_VIDEO_FORMAT_xRGB_210LE || spa_fmt == SPA_VIDEO_FORMAT_xBGR_210LE);
        for (uint32_t y = 0; y < h; y++) {
            const uint32_t *sr = (const uint32_t *)(src + (size_t)y * sstride);
            uint32_t *dr = (uint32_t *)(dst + (size_t)y * dstride);
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = sr[x];
                uint32_t c0 = (v >> 2) & 0xffu;       /* bits [9:0]   >> 2 */
                uint32_t c1 = (v >> 12) & 0xffu;      /* bits [19:10] >> 2 */
                uint32_t c2 = (v >> 22) & 0xffu;      /* bits [29:20] >> 2 */
                uint32_t a8 = fill_alpha ? 0xffu : (((v >> 30) & 3u) * 0x55u);
                uint32_t r8 = bgr_order ? c0 : c2;
                uint32_t g8 = c1;
                uint32_t b8 = bgr_order ? c2 : c0;
                dr[x] = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
            }
        }
        return;
    }

    int swap = (spa_fmt == SPA_VIDEO_FORMAT_RGBA || spa_fmt == SPA_VIDEO_FORMAT_RGBx);
    int fill_alpha = (spa_fmt == SPA_VIDEO_FORMAT_BGRx || spa_fmt == SPA_VIDEO_FORMAT_RGBx);
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t *sr = (const uint32_t *)(src + (size_t)y * sstride);
        uint32_t *dr = (uint32_t *)(dst + (size_t)y * dstride);
        if (!swap && !fill_alpha) {
            memcpy(dr, sr, (size_t)w * 4);
        } else if (!swap) {
            for (uint32_t x = 0; x < w; x++) dr[x] = sr[x] | 0xff000000u;
        } else {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = sr[x];
                dr[x] = (v & 0xff00ff00u) | ((v >> 16) & 0xff) | ((v & 0xff) << 16) | (fill_alpha ? 0xff000000u : 0);
            }
        }
    }
}

static uint32_t extract_damage(struct spa_buffer *b, uint32_t w, uint32_t h, struct plh_rect dirty[DAMAGE_MAX_RECTS])
{
    struct spa_meta *meta = spa_buffer_find_meta(b, SPA_META_VideoDamage);
    if (!meta || !meta->data || meta->size < sizeof(struct spa_meta_region))
        return 0;
    uint32_t ndirty = 0;
    uint64_t area = 0;
    uint64_t full = (uint64_t)w * (uint64_t)h;
    struct spa_meta_region *r;
    spa_meta_for_each(r, meta) {
        if (!spa_meta_region_is_valid(r))
            break;
        int32_t x0 = r->region.position.x;
        int32_t y0 = r->region.position.y;
        int64_t x1 = (int64_t)x0 + (int64_t)r->region.size.width;
        int64_t y1 = (int64_t)y0 + (int64_t)r->region.size.height;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int64_t)w) x1 = (int64_t)w;
        if (y1 > (int64_t)h) y1 = (int64_t)h;
        if (x1 <= x0 || y1 <= y0)
            continue;
        if (ndirty >= DAMAGE_MAX_RECTS)
            return 0; /* overflow: fall back to full frame */
        dirty[ndirty++] = (struct plh_rect){ x0, y0, (int32_t)x1, (int32_t)y1 };
        area += (uint64_t)(x1 - x0) * (uint64_t)(y1 - y0);
        if (full > 0 && area * 4 >= full * 3)
            return 0; /* >= 75% damaged: fall back to full frame */
    }
    return ndirty;
}

static void on_process(void *d)
{
    struct cap_pw *p = d;
    struct cap_stream *s = p->s;
    struct pw_buffer *pb, *last = NULL;
    /* keep only the most recent one */
    while ((pb = pw_stream_dequeue_buffer(p->stream))) {
        if (last) {
            copy_cursor(p, last->buffer);
            s->dropped++;
            s->dropped_since++;
            pw_stream_queue_buffer(p->stream, last);
        }
        last = pb;
    }
    if (!last) return;
    struct spa_buffer *b = last->buffer;
    copy_cursor(p, b);
    if (b->n_datas == 0) {
        pw_stream_queue_buffer(p->stream, last);
        return;
    }
    struct spa_data *dd = &b->datas[0];
    struct spa_meta_header *mh = spa_buffer_find_meta_data(b, SPA_META_Header, sizeof *mh);
    uint64_t pts = plh_now_ns();
    if (mh && mh->pts > 0 && (uint64_t)mh->pts <= pts && pts - (uint64_t)mh->pts < 1000000000ull) pts = (uint64_t)mh->pts;
    int corrupted = (dd->chunk && (dd->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) ||
                    (mh && (mh->flags & SPA_META_HEADER_FLAG_CORRUPTED));
    int is_dmabuf = (dd->type == SPA_DATA_DmaBuf);
    int has_video = !corrupted && (is_dmabuf ? (dd->fd >= 0) : (dd->data && dd->chunk && dd->chunk->size > 0));
    if (has_video && p->have_fmt) {
        uint32_t w = p->fmt.size.width, h = p->fmt.size.height;
        if (w != s->width || h != s->height) {
            if (!p->warned_size++) PLH_WARN(MOD, "stream %u: PipeWire size %ux%u != output %ux%u (cropping)", s->id, w, h, s->width, s->height);
            if (w > s->width) w = s->width;
            if (h > s->height) h = s->height;
        }
        struct plh_rect dirty[DAMAGE_MAX_RECTS];
        uint32_t ndirty = s->dropped_since ? 0 : extract_damage(b, w, h, dirty);

        if (is_dmabuf && w > 0 && h > 0) {
            struct plh_cap_frame_view dv;
            memset(&dv, 0, sizeof dv);
            for (int i = 0; i < 4; i++) dv.fd[i] = -1;
            dv.is_dmabuf = 1;
            dv.drm_fourcc = spa_fmt_to_drm_fourcc(p->fmt.format);
            dv.width = w;
            dv.height = h;
            dv.modifier = p->modifier;
            int nplanes = (int)(b->n_datas < 4 ? b->n_datas : 4);
            dv.num_planes = nplanes;
            dv.buf_key = ((uint64_t)s->id << 48) ^ ((uint64_t)(uintptr_t)b * 0x9e3779b97f4a7c15ull);
            int dmabuf_ok = (dv.drm_fourcc != 0 && nplanes >= 1);
            for (int i = 0; i < nplanes && dmabuf_ok; i++) {
                struct spa_data *di = &b->datas[i];
                if (di->type != SPA_DATA_DmaBuf || di->fd < 0) {
                    dmabuf_ok = 0;
                    break;
                }
                dv.fd[i] = (int)di->fd;
                dv.offset[i] = di->chunk ? di->chunk->offset : 0;
                uint32_t def_pitch = spa_fmt_is_p010(p->fmt.format)
                                         ? (w * 2)
                                         : (i == 0 ? w * 4 : w);
                dv.pitch[i] = (di->chunk && di->chunk->stride > 0)
                                  ? (uint32_t)di->chunk->stride
                                  : def_pitch;
                dv.obj_size[i] = di->maxsize ? (uint64_t)di->maxsize : (uint64_t)dv.pitch[i] * h;
            }

            if (dmabuf_ok) {
                uint32_t slot;
                uint8_t *dst = cap_stream_begin_frame(s, &slot);
                if (dst) {
                    cap_stream_attach_dmabuf(s, slot, &dv);
                    int copied = 0;
                    if (p->modifier == DRM_FORMAT_MOD_LINEAR && !spa_fmt_is_p010(p->fmt.format)) {
                        uint32_t off = dv.offset[0];
                        uint32_t sstride = dv.pitch[0];
                        uint64_t need = (uint64_t)(h - 1) * sstride + (uint64_t)w * 4;
                        if (sstride >= w * 4) {
                            if (dd->data && dd->maxsize >= off && need <= (uint64_t)(dd->maxsize - off)) {
                                copy_pixels_bgra(dst, s->stride, (const uint8_t *)dd->data + off, sstride, w, h, p->fmt.format);
                                copied = 1;
                            } else {
                                size_t map_len = dd->maxsize ? (size_t)dd->maxsize : (size_t)off + (size_t)sstride * h;
                                if (map_len >= off && need <= (uint64_t)(map_len - off)) {
                                    void *mapped = mmap(NULL, map_len, PROT_READ, MAP_SHARED, (int)dd->fd, 0);
                                    if (mapped != MAP_FAILED) {
                                        copy_pixels_bgra(dst, s->stride, (const uint8_t *)mapped + off, sstride, w, h, p->fmt.format);
                                        munmap(mapped, map_len);
                                        copied = 1;
                                    }
                                }
                            }
                        }
                    }
                    if (!copied && !p->slot_zeroed[slot]) {
                        memset(dst, 0, (size_t)s->stride * s->height);
                        p->slot_zeroed[slot] = 1;
                    }
                    cap_stream_commit_frame_dirty(s, slot, pts, PLH_CAP_FRAME_F_DMABUF_BACKED, dirty, ndirty);
                    p->frames++;
                }
            }
        } else if (!is_dmabuf && w > 0 && h > 0 && spa_fmt_is_p010(p->fmt.format) &&
                   dd->chunk->stride >= 0 && dd->chunk->offset < dd->maxsize) {
            uint32_t y_stride = dd->chunk->stride ? (uint32_t)dd->chunk->stride : w * 2;
            uint32_t uv_min = ((w + 1u) & ~1u) * 2u;
            uint32_t uv_h = (h + 1u) / 2u;
            const uint8_t *y_ptr = NULL;
            const uint8_t *uv_ptr = NULL;
            uint32_t uv_stride = 0;
            uint64_t y_need = (uint64_t)(h - 1) * y_stride + (uint64_t)w * 2;
            if (y_stride >= w * 2 && y_need <= dd->maxsize - dd->chunk->offset && y_need <= dd->chunk->size) {
                y_ptr = (const uint8_t *)dd->data + dd->chunk->offset;
                if (b->n_datas >= 2 && b->datas[1].data && b->datas[1].chunk &&
                    b->datas[1].chunk->stride >= 0 && b->datas[1].chunk->offset < b->datas[1].maxsize) {
                    struct spa_data *d1 = &b->datas[1];
                    uv_stride = d1->chunk->stride ? (uint32_t)d1->chunk->stride : uv_min;
                    uint64_t uv_need = (uint64_t)(uv_h - 1) * uv_stride + uv_min;
                    if (uv_stride >= uv_min && uv_need <= d1->maxsize - d1->chunk->offset && uv_need <= d1->chunk->size)
                        uv_ptr = (const uint8_t *)d1->data + d1->chunk->offset;
                } else {
                    /* Single contiguous MemFd/MemPtr buffer: UV plane immediately follows Y plane */
                    uint64_t uv_off = (uint64_t)dd->chunk->offset + (uint64_t)y_stride * h;
                    uv_stride = y_stride;
                    uint64_t uv_need = (uint64_t)(uv_h - 1) * uv_stride + uv_min;
                    if (uv_stride >= uv_min && uv_off < dd->maxsize &&
                        uv_need <= dd->maxsize - uv_off &&
                        (uint64_t)y_stride * h + uv_need <= dd->chunk->size)
                        uv_ptr = (const uint8_t *)dd->data + uv_off;
                }
            }
            if (y_ptr && uv_ptr) {
                uint32_t slot;
                uint8_t *dst = cap_stream_begin_frame(s, &slot);
                if (dst) {
                    copy_p010_to_bgra(dst, s->stride, y_ptr, y_stride, uv_ptr, uv_stride, w, h);
                    cap_stream_commit_frame_dirty(s, slot, pts, 0, dirty, ndirty);
                    p->frames++;
                }
            }
        } else if (!is_dmabuf && w > 0 && h > 0 && dd->chunk->stride >= 0 && dd->chunk->offset < dd->maxsize) {
            uint32_t sstride = dd->chunk->stride ? (uint32_t)dd->chunk->stride : w * 4;
            uint64_t need = (uint64_t)(h - 1) * sstride + (uint64_t)w * 4;
            if (sstride >= w * 4 &&
                need <= dd->maxsize - dd->chunk->offset &&
                need <= dd->chunk->size) {
                uint32_t slot;
                uint8_t *dst = cap_stream_begin_frame(s, &slot);
                if (dst) {
                    const uint8_t *src = (const uint8_t *)dd->data + dd->chunk->offset;
                    copy_pixels_bgra(dst, s->stride, src, sstride, w, h, p->fmt.format);
                    cap_stream_commit_frame_dirty(s, slot, pts, 0, dirty, ndirty);
                    p->frames++;
                }
            }
        }
    }
    pw_stream_queue_buffer(p->stream, last);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .param_changed = on_param_changed, .process = on_process,
};

struct cap_pw *cap_pw_start(struct cap_stream *s, int pw_fd, const char *target, uint32_t node_id)
{
    if (ensure_loop() < 0) return NULL;
    struct cap_pw *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->s = s;
    p->want_dmabuf = cap_dmabuf_enabled();
    p->want_hdr = pw_hdr_enabled();
    p->modifier = DRM_FORMAT_MOD_INVALID;
    p->conn = conn_get(pw_fd);
    if (!p->conn) { free(p); return NULL; }
    struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                    PW_KEY_MEDIA_ROLE, "Screen", NULL);
    if (target) pw_properties_set(props, PW_KEY_TARGET_OBJECT, target);
    char name[96];
    snprintf(name, sizeof name, "plh-capture-%s", s->out.name);
    p->stream = pw_stream_new(p->conn->core, name, props);
    if (!p->stream) { conn_put(p->conn); free(p); return NULL; }
    pw_stream_add_listener(p->stream, &p->listener, &stream_events, p);

    uint8_t buf[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    uint32_t fps = s->max_fps ? s->max_fps : (s->out.refresh_mhz ? (s->out.refresh_mhz + 500) / 1000 : 60);
    if (fps < 1) fps = 1;
    if (fps > 240) fps = 240;
    p->fps = fps;
    const struct spa_pod *params[2];
    uint32_t nparams = 0;
    if (p->want_dmabuf) {
        params[nparams++] = build_enum_format_pod(&b, s->width, s->height, fps, 1, 0, 0, p->want_hdr);
        params[nparams++] = build_enum_format_pod(&b, s->width, s->height, fps, 0, 0, 0, p->want_hdr);
    } else {
        params[nparams++] = build_enum_format_pod(&b, s->width, s->height, fps, 0, 0, 0, p->want_hdr);
    }
    int r = pw_stream_connect(p->stream, PW_DIRECTION_INPUT, node_id ? node_id : PW_ID_ANY,
                              PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, nparams);
    if (r < 0) {
        PLH_ERR(MOD, "pw_stream_connect : %s", spa_strerror(r));
        cap_pw_stop(p);
        return NULL;
    }
    PLH_INFO(MOD, "stream %u: connecting to node %s (id %u)", s->id, target ? target : "?", node_id);
    return p;
}

void cap_pw_stop(struct cap_pw *p)
{
    if (!p) return;
    if (p->stream) {
        spa_hook_remove(&p->listener);
        pw_stream_destroy(p->stream);
    }
    conn_put(p->conn);
    free(p);
}
