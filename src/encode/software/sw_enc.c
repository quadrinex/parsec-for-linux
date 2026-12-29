/* Last-resort software backend: x264 loaded with dlopen (no hard
 * dependency). H.264 only; CPU inputs (NV12, XRGB/ARGB/XBGR/ABGR 32 bits). */
#define _POSIX_C_SOURCE 200809L
#include "../plh_enc_internal.h"
#include <stdio.h>
#include <string.h>

#if defined(__has_include)
#if __has_include(<x264.h>)
#define PLH_HAVE_X264_H 1
#endif
#else
#define PLH_HAVE_X264_H 1
#endif

#if !defined(PLH_HAVE_X264_H)
static int sw_query_caps(const char *dev, plh_enc_caps *c)
{
    (void)dev; (void)c;
    return -1;
}
static plh_encoder *sw_create(const char *dev, const plh_enc_params *p, char *err, size_t el)
{
    (void)dev; (void)p;
    if (err && el) snprintf(err, el, "software: built without x264 headers");
    return NULL;
}
const struct plh_enc_backend plh_enc_backend_software = {
    .name = "software",
    .query_caps = sw_query_caps,
    .create = sw_create,
};
#else
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <x264.h>   /* types only: symbols come from dlopen */
#ifdef __SSE2__
#include <emmintrin.h>
#endif

#define FOURCC(a,b,c,d) ((uint32_t)(a)|(uint32_t)(b)<<8|(uint32_t)(c)<<16|(uint32_t)(d)<<24)
#define F_NV12 FOURCC('N','V','1','2')
#define F_XR24 FOURCC('X','R','2','4')
#define F_AR24 FOURCC('A','R','2','4')
#define F_XB24 FOURCC('X','B','2','4')
#define F_AB24 FOURCC('A','B','2','4')

#define STR2(x) #x
#define STR(x) STR2(x)

struct x264_api {
    void *h;
    void (*param_default_preset)(x264_param_t *, const char *, const char *);
    int  (*param_apply_profile)(x264_param_t *, const char *);
    x264_t *(*encoder_open)(x264_param_t *);
    int  (*encoder_encode)(x264_t *, x264_nal_t **, int *, x264_picture_t *, x264_picture_t *);
    void (*encoder_close)(x264_t *);
    int  (*encoder_reconfig)(x264_t *, x264_param_t *);
    int  (*encoder_headers)(x264_t *, x264_nal_t **, int *);
    void (*picture_init)(x264_picture_t *);
};
static struct x264_api X;
static pthread_once_t x264_once = PTHREAD_ONCE_INIT;
static int x264_loaded = -1;

static void load_x264_once(void)
{
    const char *names[] = { "libx264.so." STR(X264_BUILD), "libx264.so", NULL };
    void *h = NULL;
    for (int i = 0; names[i] && !h; i++) h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!h) return;
#define SYM(f, n) if (!(X.f = dlsym(h, n))) { dlclose(h); memset(&X, 0, sizeof X); return; }
    SYM(param_default_preset, "x264_param_default_preset")
    SYM(param_apply_profile, "x264_param_apply_profile")
    SYM(encoder_open, "x264_encoder_open_" STR(X264_BUILD))
    SYM(encoder_encode, "x264_encoder_encode")
    SYM(encoder_close, "x264_encoder_close")
    SYM(encoder_reconfig, "x264_encoder_reconfig")
    SYM(encoder_headers, "x264_encoder_headers")
    SYM(picture_init, "x264_picture_init")
#undef SYM
    X.h = h;
    x264_loaded = 0;
}

static int load_x264(void)
{
    pthread_once(&x264_once, load_x264_once);
    return x264_loaded;
}

struct plh_surface { uint32_t fourcc, w, h; uint8_t *data[2]; uint32_t stride[2]; };

typedef struct {
    struct plh_encoder base;
    plh_enc_params p;
    x264_t *x;
    uint8_t *out; size_t out_cap;
    x264_param_t xparam;
    uint8_t *nv12; uint32_t nv12_stride;
    uint64_t frame_index;
    int vbv_auto;
} sw_enc;
#define E(pe) ((sw_enc *)(pe))

static int sw_query_caps(const char *device, plh_enc_caps *c)
{
    (void)device;
    if (load_x264()) return -1;
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "software");
    snprintf(c->device, sizeof c->device, "x264 build %d (dlopen)", X264_BUILD);
    c->h264 = 1; c->h264_max_w = c->h264_max_h = 8192;
    c->dmabuf_import = 0; c->rgb_input = 1;
    return 0;
}

static void sw_destroy(plh_encoder *pe)
{
    sw_enc *e = E(pe);
    if (e->x) X.encoder_close(e->x);
    free(e->out); free(e->nv12); free(e);
}

static plh_encoder *sw_create(const char *device, const plh_enc_params *pin, char *err, size_t errlen)
{
    (void)device;
#define SW_ERR(...) do { if (err && errlen) snprintf(err, errlen, __VA_ARGS__); } while (0)
    if (load_x264()) { SW_ERR("software: libx264 not found"); return NULL; }
    if (pin->codec == PLH_CODEC_HEVC) { SW_ERR("software: HEVC not supported"); return NULL; }
    if (pin->codec == PLH_CODEC_AV1)  { SW_ERR("software: AV1 not supported"); return NULL; }
    if (pin->codec != PLH_CODEC_H264) { SW_ERR("software: unsupported codec %d", (int)pin->codec); return NULL; }
    if (pin->hdr10) { SW_ERR("software: HDR10 not supported"); return NULL; }
    if ((pin->width & 1) || (pin->height & 1) || !pin->width || !pin->height) {
        SW_ERR("software: even dimensions required"); return NULL;
    }
    sw_enc *e = calloc(1, sizeof *e);
    if (!e) { SW_ERR("software: out of memory"); return NULL; }
    e->base.be = &plh_enc_backend_software;
    e->p = *pin;
    e->vbv_auto = (pin->vbv_size == 0);
    plh_enc_params *p = &e->p;
    if (!p->fps_num) { p->fps_num = 60; p->fps_den = 1; }
    if (!p->fps_den) p->fps_den = 1;
    if (!p->qp_i) p->qp_i = 26;
    if (p->rc != PLH_RC_CQP && !p->bitrate) p->bitrate = 20000000;
    if (!p->peak_bitrate || p->peak_bitrate < p->bitrate) p->peak_bitrate = p->bitrate;
    if (!p->vbv_size) {
        uint64_t vbv = (uint64_t)p->bitrate * p->fps_den * 4 / p->fps_num;
        if (vbv > UINT32_MAX) vbv = UINT32_MAX;
        p->vbv_size = vbv < 1 ? 1u : (uint32_t)vbv;
    }

    const char *preset = p->quality >= 2 ? "veryfast" : p->quality == 1 ? "superfast" : "ultrafast";
    x264_param_t xp;
    X.param_default_preset(&xp, preset, "zerolatency");
    xp.i_csp = X264_CSP_NV12;
    xp.i_width = (int)p->width; xp.i_height = (int)p->height;
    xp.i_fps_num = p->fps_num; xp.i_fps_den = p->fps_den;
    xp.i_timebase_num = 1; xp.i_timebase_den = 1000000;
    xp.i_bframe = 0; xp.b_repeat_headers = 1; xp.b_annexb = 1; xp.b_intra_refresh = 0;
    xp.i_keyint_max = p->idr_period
        ? (p->idr_period > (uint32_t)INT_MAX ? INT_MAX : (int)p->idr_period)
        : X264_KEYINT_MAX_INFINITE;
    xp.i_keyint_min = 1; xp.i_scenecut_threshold = 0;
    xp.b_vfr_input = 0;
    xp.vui.b_fullrange = p->full_range;
    xp.vui.i_colmatrix = 1; xp.vui.i_colorprim = 1; xp.vui.i_transfer = 1;
    xp.b_aud = 0;
    xp.i_log_level = X264_LOG_NONE;
    if (p->rc == PLH_RC_CQP) {
        xp.rc.i_rc_method = X264_RC_CQP; xp.rc.i_qp_constant = (int)p->qp_i;
    } else {
        int kbps = (int)(p->bitrate / 1000);
        if (kbps < 1) kbps = 1;
        int peak_kbps = (int)(p->peak_bitrate / 1000);
        if (peak_kbps < kbps) peak_kbps = kbps;
        int vbv_kbits = (int)(p->vbv_size / 1000);
        if (vbv_kbits < 1) vbv_kbits = 1;
        xp.rc.i_rc_method = X264_RC_ABR;
        xp.rc.i_bitrate = kbps;
        xp.rc.i_vbv_max_bitrate = p->rc == PLH_RC_CBR ? kbps : peak_kbps;
        xp.rc.i_vbv_buffer_size = vbv_kbits;
        if (p->rc == PLH_RC_CBR) xp.rc.b_filler = 0;
    }
    if (p->min_qp) xp.rc.i_qp_min = (int)p->min_qp;
    if (p->max_qp) xp.rc.i_qp_max = (int)p->max_qp;
    const char *prof = p->profile == PLH_PROFILE_H264_CB ? "baseline" :
                       p->profile == PLH_PROFILE_H264_MAIN ? "main" : "high";
    if (X.param_apply_profile(&xp, prof)) { SW_ERR("software: profile %s rejected", prof); free(e); return NULL; }
    e->xparam = xp;
    e->x = X.encoder_open(&xp);
    if (!e->x) { SW_ERR("software: x264_encoder_open failed"); free(e); return NULL; }
#undef SW_ERR
    return &e->base;
}

static int fmt_ok(uint32_t f) { return f == F_NV12 || f == F_XR24 || f == F_AR24 || f == F_XB24 || f == F_AB24; }

static plh_surface *sw_alloc(plh_encoder *pe, uint32_t f)
{
    sw_enc *e = E(pe);
    if (!fmt_ok(f)) { plh_enc_seterr(pe, "software: DRM format 0x%08x not supported", f); return NULL; }
    plh_surface *s = calloc(1, sizeof *s);
    if (!s) { plh_enc_seterr(pe, "software: out of memory"); return NULL; }
    s->fourcc = f; s->w = e->p.width; s->h = e->p.height;
    if (f == F_NV12) {
        s->stride[0] = s->stride[1] = s->w;
        s->data[0] = malloc((size_t)s->w * s->h);
        s->data[1] = malloc((size_t)s->w * s->h / 2);
    } else {
        s->stride[0] = s->w * 4;
        s->data[0] = malloc((size_t)s->w * 4 * s->h);
    }
    if (!s->data[0] || (f == F_NV12 && !s->data[1])) {
        free(s->data[0]); free(s->data[1]); free(s);
        plh_enc_seterr(pe, "software: out of memory");
        return NULL;
    }
    return s;
}

static int sw_upload(plh_encoder *pe, plh_surface *s, const void *const pl[2], const uint32_t st[2])
{
    (void)pe;
    uint32_t rb = s->fourcc == F_NV12 ? s->w : s->w * 4;
    for (uint32_t y = 0; y < s->h; y++)
        memcpy(s->data[0] + (size_t)y * s->stride[0], (const uint8_t *)pl[0] + (size_t)y * st[0], rb);
    if (s->fourcc == F_NV12)
        for (uint32_t y = 0; y < s->h / 2; y++)
            memcpy(s->data[1] + (size_t)y * s->stride[1], (const uint8_t *)pl[1] + (size_t)y * st[1], s->w);
    return 0;
}

static void sw_release(plh_encoder *pe, plh_surface *s)
{
    (void)pe;
    free(s->data[0]); free(s->data[1]); free(s);
}

/* 32-bit RGB -> NV12 BT.709, limited (or full) range. r,g,b offsets within the 4-byte word. */
static inline void rgb_to_nv12_block2x2(const plh_surface *s, uint32_t j, uint32_t i,
                                        int ro, int go, int bo, int full,
                                        uint8_t *y, uint32_t ys, uint8_t *uv, uint32_t uvs)
{
    int su = 0, sv = 0;
    for (int dj = 0; dj < 2; dj++)
        for (int di = 0; di < 2; di++) {
            const uint8_t *px = s->data[0] + (size_t)(j + dj) * s->stride[0] + (size_t)(i + di) * 4;
            int r = px[ro], g = px[go], b = px[bo];
            int yy = full ? (54 * r + 183 * g + 19 * b + 128) >> 8
                          : ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
            y[(size_t)(j + dj) * ys + i + di] = (uint8_t)yy;
            int cb, cr;
            if (full) { cb = (-29 * r - 99 * g + 128 * b) >> 8; cr = (128 * r - 116 * g - 12 * b) >> 8; }
            else      { cb = (-26 * r - 87 * g + 112 * b) >> 8; cr = (112 * r - 102 * g - 10 * b) >> 8; }
            su += cb; sv += cr;
        }
    int u = (su + 2) / 4 + 128, v = (sv + 2) / 4 + 128;
    uv[(size_t)(j / 2) * uvs + i] = (uint8_t)(u < 0 ? 0 : u > 255 ? 255 : u);
    uv[(size_t)(j / 2) * uvs + i + 1] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

#ifdef __SSE2__
static inline __m128i madd_hadd4(__m128i lo, __m128i hi, __m128i coeff)
{
    __m128i m0 = _mm_madd_epi16(lo, coeff);
    __m128i m1 = _mm_madd_epi16(hi, coeff);
    __m128i ev = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(m0), _mm_castsi128_ps(m1), _MM_SHUFFLE(2, 0, 2, 0)));
    __m128i od = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(m0), _mm_castsi128_ps(m1), _MM_SHUFFLE(3, 1, 3, 1)));
    return _mm_add_epi32(ev, od);
}

static void rgb_to_nv12_sse2(const plh_surface *s, int bgr, int full,
                             uint8_t *y, uint32_t ys, uint8_t *uv, uint32_t uvs)
{
    const int16_t yr = full ? 54 : 47,   yg = full ? 183 : 157, yb = full ? 19 : 16;
    const int16_t ur = full ? -29 : -26, ug = full ? -99 : -87, ub = full ? 128 : 112;
    const int16_t vr = full ? 128 : 112, vg = full ? -116 : -102, vb = full ? -12 : -10;

    const __m128i cy = bgr ? _mm_setr_epi16(yb, yg, yr, 0, yb, yg, yr, 0)
                           : _mm_setr_epi16(yr, yg, yb, 0, yr, yg, yb, 0);
    const __m128i cu = bgr ? _mm_setr_epi16(ub, ug, ur, 0, ub, ug, ur, 0)
                           : _mm_setr_epi16(ur, ug, ub, 0, ur, ug, ub, 0);
    const __m128i cv = bgr ? _mm_setr_epi16(vb, vg, vr, 0, vb, vg, vr, 0)
                           : _mm_setr_epi16(vr, vg, vb, 0, vr, vg, vb, 0);
    const __m128i zero = _mm_setzero_si128();
    const __m128i r128 = _mm_set1_epi32(128);
    const __m128i r512 = _mm_set1_epi32(512);
    const __m128i yoff = _mm_set1_epi32(full ? 0 : 16);
    const __m128i c128 = _mm_set1_epi32(128);

    const int ro = bgr ? 2 : 0, go = 1, bo = bgr ? 0 : 2;
    const uint32_t w16 = s->w & ~15u;

    for (uint32_t j = 0; j < s->h; j += 2) {
        const uint8_t *src0 = s->data[0] + (size_t)j * s->stride[0];
        const uint8_t *src1 = src0 + s->stride[0];
        uint8_t *dst_y0 = y + (size_t)j * ys;
        uint8_t *dst_y1 = dst_y0 + ys;
        uint8_t *dst_uv = uv + (size_t)(j / 2) * uvs;

        uint32_t i = 0;
        for (; i < w16; i += 16) {
            __m128i y0_16[2], y1_16[2], uv_16[2];
            for (int k = 0; k < 2; k++) {
                const uint8_t *p0 = src0 + (size_t)(i + (uint32_t)k * 8) * 4;
                const uint8_t *p1 = src1 + (size_t)(i + (uint32_t)k * 8) * 4;

                __m128i a0 = _mm_loadu_si128((const __m128i *)p0);
                __m128i a1 = _mm_loadu_si128((const __m128i *)(p0 + 16));
                __m128i b0 = _mm_loadu_si128((const __m128i *)p1);
                __m128i b1 = _mm_loadu_si128((const __m128i *)(p1 + 16));

                __m128i a0l = _mm_unpacklo_epi8(a0, zero), a0h = _mm_unpackhi_epi8(a0, zero);
                __m128i a1l = _mm_unpacklo_epi8(a1, zero), a1h = _mm_unpackhi_epi8(a1, zero);
                __m128i b0l = _mm_unpacklo_epi8(b0, zero), b0h = _mm_unpackhi_epi8(b0, zero);
                __m128i b1l = _mm_unpacklo_epi8(b1, zero), b1h = _mm_unpackhi_epi8(b1, zero);

                __m128i ya0 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(madd_hadd4(a0l, a0h, cy), r128), 8), yoff);
                __m128i ya1 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(madd_hadd4(a1l, a1h, cy), r128), 8), yoff);
                y0_16[k] = _mm_packs_epi32(ya0, ya1);

                __m128i yb0 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(madd_hadd4(b0l, b0h, cy), r128), 8), yoff);
                __m128i yb1 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(madd_hadd4(b1l, b1h, cy), r128), 8), yoff);
                y1_16[k] = _mm_packs_epi32(yb0, yb1);

                __m128i v0 = _mm_add_epi16(a0l, b0l);
                __m128i v1 = _mm_add_epi16(a0h, b0h);
                __m128i sum01 = _mm_add_epi16(_mm_unpacklo_epi64(v0, v1), _mm_unpackhi_epi64(v0, v1));

                __m128i v2 = _mm_add_epi16(a1l, b1l);
                __m128i v3 = _mm_add_epi16(a1h, b1h);
                __m128i sum23 = _mm_add_epi16(_mm_unpacklo_epi64(v2, v3), _mm_unpackhi_epi64(v2, v3));

                __m128i u4 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(madd_hadd4(sum01, sum23, cu), r512), 10), c128);
                __m128i v4 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(madd_hadd4(sum01, sum23, cv), r512), 10), c128);

                uv_16[k] = _mm_packs_epi32(_mm_unpacklo_epi32(u4, v4), _mm_unpackhi_epi32(u4, v4));
            }
            _mm_storeu_si128((__m128i *)(dst_y0 + i), _mm_packus_epi16(y0_16[0], y0_16[1]));
            _mm_storeu_si128((__m128i *)(dst_y1 + i), _mm_packus_epi16(y1_16[0], y1_16[1]));
            _mm_storeu_si128((__m128i *)(dst_uv + i), _mm_packus_epi16(uv_16[0], uv_16[1]));
        }

        for (; i < s->w; i += 2)
            rgb_to_nv12_block2x2(s, j, i, ro, go, bo, full, y, ys, uv, uvs);
    }
}
#endif

static void rgb_to_nv12(const plh_surface *s, int bgr, int full,
                        uint8_t *y, uint32_t ys, uint8_t *uv, uint32_t uvs)
{
#ifdef __SSE2__
    rgb_to_nv12_sse2(s, bgr, full, y, ys, uv, uvs);
#else
    const int ro = bgr ? 2 : 0, go = 1, bo = bgr ? 0 : 2;
    for (uint32_t j = 0; j < s->h; j += 2)
        for (uint32_t i = 0; i < s->w; i += 2)
            rgb_to_nv12_block2x2(s, j, i, ro, go, bo, full, y, ys, uv, uvs);
#endif
}

static int sw_encode(plh_encoder *pe, plh_surface *in, uint64_t pts, unsigned flags, plh_packet *out)
{
    sw_enc *e = E(pe);
    uint64_t t0 = plh_enc_now_ns();
    x264_picture_t pic, pout;
    X.picture_init(&pic);
    pic.i_pts = (int64_t)pts;
    pic.img.i_csp = X264_CSP_NV12;
    if (in->fourcc == F_NV12) {
        pic.img.i_plane = 2;
        pic.img.plane[0] = in->data[0]; pic.img.i_stride[0] = (int)in->stride[0];
        pic.img.plane[1] = in->data[1]; pic.img.i_stride[1] = (int)in->stride[1];
    } else {
        if (!e->nv12) {
            e->nv12_stride = e->p.width;
            e->nv12 = malloc((size_t)e->nv12_stride * e->p.height * 3 / 2);
            if (!e->nv12) { plh_enc_seterr(pe, "software: out of memory"); return -1; }
        }
        uint8_t *y = e->nv12, *uv = e->nv12 + (size_t)e->nv12_stride * e->p.height;
        /* bytes in memory (little-endian): XRGB8888 = B,G,R,X; XBGR8888 = R,G,B,X */
        int bgr = in->fourcc == F_XR24 || in->fourcc == F_AR24;
        rgb_to_nv12(in, bgr, e->p.full_range, y, e->nv12_stride, uv, e->nv12_stride);
        pic.img.i_plane = 2;
        pic.img.plane[0] = y;  pic.img.i_stride[0] = (int)e->nv12_stride;
        pic.img.plane[1] = uv; pic.img.i_stride[1] = (int)e->nv12_stride;
    }
    int idr = e->frame_index == 0 || (flags & PLH_ENC_FORCE_IDR);
    pic.i_type = idr ? X264_TYPE_IDR : X264_TYPE_AUTO;
    x264_nal_t *nal; int nn = 0;
    int sz = X.encoder_encode(e->x, &nal, &nn, &pic, &pout);
    if (sz < 0) { plh_enc_seterr(pe, "software: x264_encoder_encode failed"); return -1; }
    if (sz == 0) { plh_enc_seterr(pe, "software: no output (unexpected internal delay)"); return -1; }
    if ((size_t)sz > e->out_cap) {
        uint8_t *n = realloc(e->out, (size_t)sz);
        if (!n) { plh_enc_seterr(pe, "software: out of memory"); return -1; }
        e->out = n; e->out_cap = (size_t)sz;
    }
    memcpy(e->out, nal[0].p_payload, (size_t)sz);
    out->data = e->out; out->size = (size_t)sz;
    out->keyframe = pout.b_keyframe ? 1 : 0;
    out->pts = pts; out->frame_index = e->frame_index++;
    out->t_submit_ns = t0; out->t_done_ns = plh_enc_now_ns();
    return 0;
}

static int sw_set_bitrate(plh_encoder *pe, uint32_t br, uint32_t peak)
{
    sw_enc *e = E(pe);
    if (e->p.rc == PLH_RC_CQP) { plh_enc_seterr(pe, "software: CQP has no bitrate"); return -1; }
    if (!br) { plh_enc_seterr(pe, "software: bitrate must be non-zero"); return -1; }
    if (!peak || peak < br) peak = br;
    uint64_t vbv = (uint64_t)br * e->p.fps_den * 4 / e->p.fps_num;
    if (vbv > UINT32_MAX) vbv = UINT32_MAX;
    uint32_t vbv32 = vbv < 1 ? 1u : (uint32_t)vbv;
    int kbps = (int)(br / 1000);
    if (kbps < 1) kbps = 1;
    int peak_kbps = (int)(peak / 1000);
    if (peak_kbps < kbps) peak_kbps = kbps;
    int vbv_kbits = (int)(vbv32 / 1000);
    if (vbv_kbits < 1) vbv_kbits = 1;
    x264_param_t next = e->xparam;
    next.rc.i_bitrate = kbps;
    next.rc.i_vbv_max_bitrate = e->p.rc == PLH_RC_CBR ? kbps : peak_kbps;
    next.rc.i_vbv_buffer_size = vbv_kbits;
    if (X.encoder_reconfig(e->x, &next) < 0) { plh_enc_seterr(pe, "software: reconfig rejected"); return -1; }
    e->p.bitrate = br; e->p.peak_bitrate = peak; e->p.vbv_size = vbv32;
    e->xparam = next;
    return 0;
}

static int sw_set_fps(plh_encoder *pe, uint32_t fps_num, uint32_t fps_den)
{
    sw_enc *e = E(pe);
    if (fps_num < 1 || fps_num > 65535 || fps_den < 1 || fps_den > 65535) {
        plh_enc_seterr(pe, "software: invalid frame rate (%u/%u)", fps_num, fps_den);
        return -1;
    }
    x264_param_t next = e->xparam;
    next.i_fps_num = fps_num;
    next.i_fps_den = fps_den;
    uint32_t new_vbv = e->p.vbv_size;
    if (e->p.rc != PLH_RC_CQP && e->vbv_auto) {
        uint64_t vbv = (uint64_t)e->p.bitrate * fps_den * 4 / fps_num;
        if (vbv > UINT32_MAX) vbv = UINT32_MAX;
        new_vbv = vbv < 1 ? 1u : (uint32_t)vbv;
        int vbv_kbits = (int)(new_vbv / 1000);
        if (vbv_kbits < 1) vbv_kbits = 1;
        next.rc.i_vbv_buffer_size = vbv_kbits;
    }
    if (X.encoder_reconfig(e->x, &next) < 0) {
        plh_enc_seterr(pe, "software: fps reconfig rejected");
        return -1;
    }
    e->p.fps_num = fps_num;
    e->p.fps_den = fps_den;
    e->p.vbv_size = new_vbv;
    e->xparam = next;
    return 0;
}

static int sw_set_qp(plh_encoder *pe, uint32_t qp_i, uint32_t qp_p)
{
    sw_enc *e = E(pe);
    if (qp_i > 51 || qp_p > 51) {
        plh_enc_seterr(pe, "software: invalid QP (%u/%u)", qp_i, qp_p);
        return -1;
    }
    uint32_t q = qp_i ? qp_i : (qp_p ? qp_p : e->p.qp_i);
    if (e->p.rc == PLH_RC_CQP) {
        x264_param_t next = e->xparam;
        next.rc.i_qp_constant = (int)q;
        if (X.encoder_reconfig(e->x, &next) < 0) {
            plh_enc_seterr(pe, "software: QP reconfig rejected");
            return -1;
        }
        e->xparam = next;
    }
    if (qp_i) e->p.qp_i = qp_i;
    if (qp_p) e->p.qp_p = qp_p;
    return 0;
}

static int sw_get_extradata(plh_encoder *pe, uint8_t *buf, size_t cap)
{
    sw_enc *e = E(pe);
    x264_nal_t *nals = NULL;
    int nnals = 0;
    int sz = X.encoder_headers(e->x, &nals, &nnals);
    if (sz < 0 || !nals || nnals <= 0) {
        plh_enc_seterr(pe, "software: x264_encoder_headers failed");
        return -1;
    }
    size_t total = 0;
    for (int i = 0; i < nnals; i++) {
        if (nals[i].i_type == NAL_SPS || nals[i].i_type == NAL_PPS)
            total += (size_t)nals[i].i_payload;
    }
    if (total == 0) {
        total = (size_t)sz;
        if (buf) {
            if (total > cap) { plh_enc_seterr(pe, "software: extradata buffer too small"); return -1; }
            memcpy(buf, nals[0].p_payload, total);
        }
        return (int)total;
    }
    if (buf) {
        if (total > cap) { plh_enc_seterr(pe, "software: extradata buffer too small"); return -1; }
        size_t off = 0;
        for (int i = 0; i < nnals; i++) {
            if (nals[i].i_type == NAL_SPS || nals[i].i_type == NAL_PPS) {
                memcpy(buf + off, nals[i].p_payload, (size_t)nals[i].i_payload);
                off += (size_t)nals[i].i_payload;
            }
        }
    }
    return (int)total;
}

const struct plh_enc_backend plh_enc_backend_software = {
    .name = "software",
    .query_caps = sw_query_caps, .create = sw_create, .destroy = sw_destroy,
    .import_dmabuf = NULL, .alloc_surface = sw_alloc, .upload = sw_upload,
    .release_surface = sw_release, .encode = sw_encode, .set_bitrate = sw_set_bitrate,
    .set_fps = sw_set_fps, .set_qp = sw_set_qp, .get_extradata = sw_get_extradata,
};
#endif /* PLH_HAVE_X264_H */
