/* VA-API backend (tested on radeonsi): low-latency H.264 / HEVC.
 *
 * - No B-frames, 1 reference (previous frame), infinite GOP, IDR on demand.
 * - One frame -> one packet, synchronous (vaSyncSurface + vaMapBuffer).
 * - 32-bit RGB inputs converted to NV12 on the GPU (VAProcPipeline, BT.709).
 * - Headers (VPS/SPS/PPS, slice headers) are written by us (bitstream/) and
 *   passed as "packed headers": Mesa 26 radeonsi does not generate them itself
 *   (without them: bare slices, undecodable stream — observed on 2026-10-30).
 *   SPS/PPS repeated at every IDR.
 */
#define _GNU_SOURCE
#include "../plh_enc_internal.h"
#include "../bitstream/plh_hdr.h"

#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#include <va/va_vpp.h>
#if VA_CHECK_VERSION(1, 16, 0)
#define PLH_HAVE_VA_AV1_ENC 1
#include <va/va_enc_av1.h>
#endif
#include <drm_fourcc.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NREF 2

struct plh_surface {
    VASurfaceID id;
    int         rgb;      /* needs VPP */
    int         is_10bit; /* P010 or 10-bit RGB */
    uint32_t    fourcc;
    uint32_t    va_fourcc;
    uint32_t    w, h;
};

typedef struct va_enc {
    struct plh_encoder base;
    int         fd;
    VADisplay   dpy;
    plh_enc_params p;
    VAProfile   profile;
    VAEntrypoint ep;
    VAConfigID  cfg, vpp_cfg;
    VAContextID ctx, vpp_ctx;
    VASurfaceID recon[NREF];
    VASurfaceID nv12;          /* VPP target (NV12 for 8-bit, P010 for 10-bit) */
    VABufferID  coded;
    uint32_t    coded_size;
    uint32_t    aw, ah;        /* aligned sizes */
    int         is_10bit;      /* 1 = 10-bit P010 recon/input (HEVC Main10 / AV1 10-bit) */
    /* GOP state */
    uint64_t    frame_index;
    uint32_t    frames_since_idr;
    uint32_t    idr_count;
    int         cur;           /* current recon index */
    int         params_dirty;
    /* output buffer */
    uint8_t    *out;
    size_t      out_cap;
    /* HEVC attributes */
    VAConfigAttribValEncHEVCFeatures   hevc_feat;
    VAConfigAttribValEncHEVCBlockSizes hevc_bs;
#ifdef PLH_HAVE_VA_AV1_ENC
    /* AV1 attributes */
    VAConfigAttribValEncAV1     av1_feat;
    VAConfigAttribValEncAV1Ext1 av1_ext1;
    VAConfigAttribValEncAV1Ext2 av1_ext2;
    uint32_t                    av1_packed_headers;
#endif
    plh_hdr_cfg hdr;
    int         radeonsi;      /* quality_level = Mesa bit field */
    int         has_packed_picture;
    int         vbv_auto;
} va_enc;

#define E(x) ((va_enc *)(x))
#define VACHK(e, call) do { VAStatus st_ = (call); if (st_ != VA_STATUS_SUCCESS) { \
    plh_enc_seterr(&(e)->base, "%s: %s (%s:%d)", #call, vaErrorStr(st_), __FILE__, __LINE__); \
    goto fail; } } while (0)

static const char *default_device(const char *dev)
{
    if (dev && *dev) return dev;
    const char *env = getenv("PLH_ENC_DEVICE");
    return env && *env ? env : "/dev/dri/renderD128";
}

static void va_silent(void *ctx, const char *msg) { (void)ctx; (void)msg; }

static VADisplay open_display(const char *dev, int *pfd)
{
    int fd = open(default_device(dev), O_RDWR | O_CLOEXEC);
    if (fd < 0) return NULL;
    VADisplay d = vaGetDisplayDRM(fd);
    if (!d) { close(fd); return NULL; }
    vaSetInfoCallback(d, va_silent, NULL);
    int maj, min;
    if (vaInitialize(d, &maj, &min) != VA_STATUS_SUCCESS) {
        vaTerminate(d); close(fd); return NULL;
    }
    *pfd = fd;
    return d;
}

static int has_entry(VADisplay d, VAProfile prof, VAEntrypoint ep)
{
    int n = vaMaxNumEntrypoints(d);
    if (n <= 0) return 0;
    VAEntrypoint *eps = calloc((size_t)n, sizeof *eps);
    int found = 0;
    if (eps && vaQueryConfigEntrypoints(d, prof, eps, &n) == VA_STATUS_SUCCESS)
        for (int i = 0; i < n; i++) found |= eps[i] == ep;
    free(eps);
    return found;
}

static VAEntrypoint pick_enc_entry(VADisplay d, VAProfile prof)
{
    if (has_entry(d, prof, VAEntrypointEncSlice)) return VAEntrypointEncSlice;
    if (has_entry(d, prof, VAEntrypointEncSliceLP)) return VAEntrypointEncSliceLP;
    return (VAEntrypoint)0;
}

static void max_size(VADisplay d, VAProfile prof, VAEntrypoint ep, uint32_t *w, uint32_t *h)
{
    VAConfigAttrib a[2] = { { .type = VAConfigAttribMaxPictureWidth },
                            { .type = VAConfigAttribMaxPictureHeight } };
    *w = *h = 0;
    if (vaGetConfigAttributes(d, prof, ep, a, 2) == VA_STATUS_SUCCESS) {
        if (a[0].value != VA_ATTRIB_NOT_SUPPORTED) *w = a[0].value;
        if (a[1].value != VA_ATTRIB_NOT_SUPPORTED) *h = a[1].value;
    }
}

static int va_query_caps(const char *device, plh_enc_caps *c)
{
    int fd;
    VADisplay d = open_display(device, &fd);
    if (!d) return -1;
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "vaapi");
    const char *vs = vaQueryVendorString(d);
    snprintf(c->device, sizeof c->device, "%s", vs ? vs : "vaapi");
    VAProfile h264_prof = VAProfileH264High;
    VAEntrypoint h264_ep = pick_enc_entry(d, VAProfileH264High);
    if (!h264_ep) {
        h264_prof = VAProfileH264ConstrainedBaseline;
        h264_ep = pick_enc_entry(d, VAProfileH264ConstrainedBaseline);
    }
    VAEntrypoint hevc_ep = pick_enc_entry(d, VAProfileHEVCMain);
    VAEntrypoint hevc10_ep = pick_enc_entry(d, VAProfileHEVCMain10);
    c->h264 = h264_ep != 0;
    c->hevc = hevc_ep != 0;
    c->hdr10 = hevc10_ep != 0;
#ifdef PLH_HAVE_VA_AV1_ENC
    VAEntrypoint av1_ep = pick_enc_entry(d, VAProfileAV1Profile0);
    c->av1  = av1_ep != 0;
    if (c->av1) max_size(d, VAProfileAV1Profile0, av1_ep, &c->av1_max_w, &c->av1_max_h);
#endif
    if (c->h264) max_size(d, h264_prof, h264_ep, &c->h264_max_w, &c->h264_max_h);
    if (c->hevc) max_size(d, VAProfileHEVCMain, hevc_ep, &c->hevc_max_w, &c->hevc_max_h);
    c->dmabuf_import = 1;
    c->rgb_input = has_entry(d, VAProfileNone, VAEntrypointVideoProc);
    vaTerminate(d);
    close(fd);
    return 0;
}

/* ---------- niveaux ---------- */

static int h264_level(uint32_t aw, uint32_t ah, double fps)
{
    static const struct { int idc; uint32_t mbps, fs; } t[] = {
        {30, 40500, 1620}, {31, 108000, 3600}, {32, 216000, 5120},
        {40, 245760, 8192}, {41, 245760, 8192}, {42, 522240, 8704},
        {50, 589824, 22080}, {51, 983040, 36864}, {52, 2073600, 36864},
        {60, 4177920, 139264}, {61, 8355840, 139264}, {62, 16711680, 139264},
    };
    uint32_t fs = (aw / 16) * (ah / 16);
    double mbps = fs * fps;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (fs <= t[i].fs && mbps <= t[i].mbps) return t[i].idc;
    return 62;
}

static int hevc_level(uint32_t w, uint32_t h, double fps)
{
    static const struct { int idc; uint64_t ps; double sr; } t[] = {
        {90, 552960, 16588800}, {93, 983040, 33177600},
        {120, 2228224, 66846720}, {123, 2228224, 133693440},
        {150, 8912896, 267386880}, {153, 8912896, 534773760},
        {156, 8912896, 1069547520}, {180, 35651584, 1069547520},
        {183, 35651584, 2139095040}, {186, 35651584, 4278190080.0},
    };
    uint64_t ps = (uint64_t)w * h;
    double sr = ps * fps;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (ps <= t[i].ps && sr <= t[i].sr) return t[i].idc;
    return 186;
}

/* ---------- creation ---------- */

static void va_destroy(plh_encoder *pe)
{
    va_enc *e = E(pe);
    if (!e) return;
    if (e->dpy) {
        if (e->coded != VA_INVALID_ID) vaDestroyBuffer(e->dpy, e->coded);
        if (e->ctx != VA_INVALID_ID) vaDestroyContext(e->dpy, e->ctx);
        if (e->vpp_ctx != VA_INVALID_ID) vaDestroyContext(e->dpy, e->vpp_ctx);
        if (e->cfg != VA_INVALID_ID) vaDestroyConfig(e->dpy, e->cfg);
        if (e->vpp_cfg != VA_INVALID_ID) vaDestroyConfig(e->dpy, e->vpp_cfg);
        for (int i = 0; i < NREF; i++)
            if (e->recon[i] != VA_INVALID_SURFACE) vaDestroySurfaces(e->dpy, &e->recon[i], 1);
        if (e->nv12 != VA_INVALID_SURFACE) vaDestroySurfaces(e->dpy, &e->nv12, 1);
        vaTerminate(e->dpy);
    }
    if (e->fd >= 0) close(e->fd);
    free(e->out);
    free(e);
}

static plh_encoder *va_create(const char *device, const plh_enc_params *pin,
                              char *err, size_t errlen)
{
    if (!pin || pin->width == 0 || pin->height == 0 || pin->width > 16384 || pin->height > 16384) {
        if (err && errlen)
            snprintf(err, errlen, "vaapi: invalid dimensions (%ux%u)",
                     pin ? pin->width : 0, pin ? pin->height : 0);
        return NULL;
    }
    va_enc *e = calloc(1, sizeof *e);
    if (!e) {
        if (err && errlen) snprintf(err, errlen, "vaapi: out of memory");
        return NULL;
    }
    e->base.be = &plh_enc_backend_vaapi;
    e->fd = -1;
    e->cfg = e->vpp_cfg = VA_INVALID_ID;
    e->ctx = e->vpp_ctx = VA_INVALID_ID;
    e->coded = VA_INVALID_ID;
    e->nv12 = VA_INVALID_SURFACE;
    for (int i = 0; i < NREF; i++) e->recon[i] = VA_INVALID_SURFACE;
    e->p = *pin;
    e->vbv_auto = (pin->vbv_size == 0);
    plh_enc_params *p = &e->p;
    if (!p->fps_num) { p->fps_num = 60; p->fps_den = 1; }
    if (!p->fps_den) p->fps_den = 1;
    if (p->fps_num > 65535) p->fps_num = 65535;
    if (p->fps_den > 65535) p->fps_den = 65535;
    if (!p->qp_i) p->qp_i = 26;
    if (!p->qp_p) p->qp_p = p->qp_i;
    if (p->rc != PLH_RC_CQP) {
        if (!p->bitrate) p->bitrate = 20000000;
        if (!p->peak_bitrate || p->peak_bitrate < p->bitrate) p->peak_bitrate = p->bitrate;
        if (!p->vbv_size) {
            uint64_t vbv = (uint64_t)p->bitrate * p->fps_den * 4 / p->fps_num;
            if (vbv < 1) vbv = 1;
            if (vbv > UINT32_MAX) vbv = UINT32_MAX;
            p->vbv_size = (uint32_t)vbv;
        }
    }

    e->dpy = open_display(device, &e->fd);
    if (!e->dpy) {
        plh_enc_seterr(&e->base, "vaapi: failed to open %s", default_device(device));
        goto fail;
    }

    {
        const char *vs = vaQueryVendorString(e->dpy);
        e->radeonsi = vs && strstr(vs, "Mesa Gallium") && strstr(vs, "radeonsi");
    }
    if (p->codec == PLH_CODEC_H264) {
        if (p->hdr10) {
            plh_enc_seterr(&e->base, "vaapi: H.264 does not support 10-bit HDR10");
            goto fail;
        }
        if (!p->profile) p->profile = PLH_PROFILE_H264_HIGH;
        e->profile = p->profile == PLH_PROFILE_H264_CB ? VAProfileH264ConstrainedBaseline :
                     p->profile == PLH_PROFILE_H264_MAIN ? VAProfileH264Main : VAProfileH264High;
        e->aw = (p->width + 15) & ~15u;
        e->ah = (p->height + 15) & ~15u;
    } else if (p->codec == PLH_CODEC_HEVC) {
        int main10 = (p->hdr10 != 0 || p->profile == PLH_PROFILE_HEVC_MAIN10);
        if (main10) {
            p->hdr10 = 1;
            p->profile = PLH_PROFILE_HEVC_MAIN10;
            e->profile = VAProfileHEVCMain10;
            e->is_10bit = 1;
        } else {
            p->profile = PLH_PROFILE_HEVC_MAIN;
            e->profile = VAProfileHEVCMain;
        }
        /* surfaces aligned to 16; coded size = visible size (multiple of 8) */
        e->aw = (p->width + 15) & ~15u;
        e->ah = (p->height + 15) & ~15u;
#ifdef PLH_HAVE_VA_AV1_ENC
    } else if (p->codec == PLH_CODEC_AV1) {
        p->profile = PLH_PROFILE_AV1_MAIN;
        e->profile = VAProfileAV1Profile0;
        e->is_10bit = (p->hdr10 != 0);
        e->aw = (p->width + 63) & ~63u;
        e->ah = (p->height + 63) & ~63u;
#endif
    } else {
        plh_enc_seterr(&e->base, "vaapi: codec %d not supported", (int)p->codec);
        goto fail;
    }
    e->ep = pick_enc_entry(e->dpy, e->profile);
    if (!e->ep) {
        plh_enc_seterr(&e->base, "vaapi: profile %d not supported for encoding", p->profile);
        goto fail;
    }
    uint32_t mw, mh;
    max_size(e->dpy, e->profile, e->ep, &mw, &mh);
    if ((mw && p->width > mw) || (mh && p->height > mh)) {
        plh_enc_seterr(&e->base, "vaapi: %ux%u exceeds the driver maximum %ux%u for this codec",
                       p->width, p->height, mw, mh);
        goto fail;
    }

    uint32_t rt_fmt = e->is_10bit ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
    VAConfigAttrib at[5] = {
        { .type = VAConfigAttribRTFormat, .value = rt_fmt },
        { .type = VAConfigAttribRateControl,
          .value = p->rc == PLH_RC_CBR ? VA_RC_CBR : p->rc == PLH_RC_VBR ? VA_RC_VBR : VA_RC_CQP },
        { .type = VAConfigAttribEncHEVCFeatures },
        { .type = VAConfigAttribEncHEVCBlockSizes },
        { .type = VAConfigAttribEncPackedHeaders },
    };
    int nat = 2;
    if (p->codec == PLH_CODEC_AV1) {
#ifdef PLH_HAVE_VA_AV1_ENC
        VAConfigAttrib q = { .type = VAConfigAttribEncPackedHeaders };
        vaGetConfigAttributes(e->dpy, e->profile, e->ep, &q, 1);
        uint32_t avail = (q.value != VA_ATTRIB_NOT_SUPPORTED) ? q.value : 0u;
        uint32_t want = avail & (VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE);
        e->av1_packed_headers = want;
        if (want) {
            at[nat++] = (VAConfigAttrib){ .type = VAConfigAttribEncPackedHeaders, .value = want };
        }
        VAConfigAttrib aq[3] = {
            { .type = VAConfigAttribEncAV1 },
            { .type = VAConfigAttribEncAV1Ext1 },
            { .type = VAConfigAttribEncAV1Ext2 },
        };
        vaGetConfigAttributes(e->dpy, e->profile, e->ep, aq, 3);
        e->av1_feat.value = aq[0].value != VA_ATTRIB_NOT_SUPPORTED ? aq[0].value : 0;
        e->av1_ext1.value = aq[1].value != VA_ATTRIB_NOT_SUPPORTED ? aq[1].value : 0;
        e->av1_ext2.value = aq[2].value != VA_ATTRIB_NOT_SUPPORTED ? aq[2].value : 0;
#endif
    } else {
        VAConfigAttrib q = at[4];
        vaGetConfigAttributes(e->dpy, e->profile, e->ep, &q, 1);
        uint32_t want = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE;
        if (q.value == VA_ATTRIB_NOT_SUPPORTED || (q.value & want) != want) {
            plh_enc_seterr(&e->base, "vaapi: packed headers not supported (0x%x)", q.value);
            goto fail;
        }
        if (q.value & VA_ENC_PACKED_HEADER_PICTURE) {
            want |= VA_ENC_PACKED_HEADER_PICTURE;
            e->has_packed_picture = 1;
        }
        at[nat++] = (VAConfigAttrib){ .type = VAConfigAttribEncPackedHeaders, .value = want };
        if (p->codec == PLH_CODEC_HEVC) {
            VAConfigAttrib hq[2] = { { .type = VAConfigAttribEncHEVCFeatures },
                                     { .type = VAConfigAttribEncHEVCBlockSizes } };
            vaGetConfigAttributes(e->dpy, e->profile, e->ep, hq, 2);
            e->hevc_feat.value = hq[0].value != VA_ATTRIB_NOT_SUPPORTED ? hq[0].value : 0;
            e->hevc_bs.value   = hq[1].value != VA_ATTRIB_NOT_SUPPORTED ? hq[1].value : 0;
        }
    }
    VACHK(e, vaCreateConfig(e->dpy, e->profile, e->ep, at, nat, &e->cfg));

    VASurfaceID tmp[NREF + 1];
    if (e->is_10bit) {
        VASurfaceAttrib sa = {
            .type = VASurfaceAttribPixelFormat,
            .flags = VA_SURFACE_ATTRIB_SETTABLE,
            .value = { .type = VAGenericValueTypeInteger, .value.i = (int)VA_FOURCC_P010 },
        };
        VACHK(e, vaCreateSurfaces(e->dpy, rt_fmt, e->aw, e->ah, tmp, NREF + 1, &sa, 1));
    } else {
        VACHK(e, vaCreateSurfaces(e->dpy, rt_fmt, e->aw, e->ah, tmp, NREF + 1, NULL, 0));
    }
    for (int i = 0; i < NREF; i++) e->recon[i] = tmp[i];
    e->nv12 = tmp[NREF];
    VACHK(e, vaCreateContext(e->dpy, e->cfg, (int)e->aw, (int)e->ah, VA_PROGRESSIVE,
                             e->recon, NREF, &e->ctx));
    e->coded_size = e->is_10bit ? (e->aw * e->ah * 2 + 65536) : (e->aw * e->ah * 3 / 2 + 65536);
    VACHK(e, vaCreateBuffer(e->dpy, e->ctx, VAEncCodedBufferType, e->coded_size, 1, NULL, &e->coded));

    if (has_entry(e->dpy, VAProfileNone, VAEntrypointVideoProc)) {
        VACHK(e, vaCreateConfig(e->dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &e->vpp_cfg));
        VACHK(e, vaCreateContext(e->dpy, e->vpp_cfg, (int)e->aw, (int)e->ah, VA_PROGRESSIVE,
                                 &e->nv12, 1, &e->vpp_ctx));
    }
    {
        plh_hdr_cfg *h = &e->hdr;
        double fps = (double)p->fps_num / p->fps_den;
        h->codec = p->codec;
        h->profile = p->profile;
        h->width = p->width;
        h->height = p->height;
        h->fps_num = p->fps_num;
        h->fps_den = p->fps_den;
        h->full_range = p->full_range;
        h->hdr10 = e->is_10bit;
        h->init_qp = p->rc == PLH_RC_CQP ? (int)p->qp_i : 26;
        if (p->codec == PLH_CODEC_H264) {
            h->coded_w = e->aw;
            h->coded_h = e->ah;
            h->level_idc = h264_level(e->aw, e->ah, fps);
            h->cabac = p->profile != PLH_PROFILE_H264_CB;
            h->transform_8x8 = p->profile == PLH_PROFILE_H264_HIGH;
        } else if (p->codec == PLH_CODEC_HEVC) {
            uint32_t log2_ctb = e->hevc_bs.value ? 3 + e->hevc_bs.bits.log2_max_coding_tree_block_size_minus3 : 5;
            h->log2_min_cb_minus3 = e->hevc_bs.value ? e->hevc_bs.bits.log2_min_luma_coding_block_size_minus3 : 0;
            uint32_t mincb = 1u << (h->log2_min_cb_minus3 + 3);
            h->coded_w = (p->width + mincb - 1) & ~(mincb - 1);
            h->coded_h = (p->height + mincb - 1) & ~(mincb - 1);
            h->level_idc = hevc_level(h->coded_w, h->coded_h, fps);
            h->log2_diff_max_min_cb = (int)log2_ctb - 3 - h->log2_min_cb_minus3;
            h->log2_min_tb_minus2 = e->hevc_bs.value ? e->hevc_bs.bits.log2_min_luma_transform_block_size_minus2 : 0;
            h->log2_diff_max_min_tb = (e->hevc_bs.value ? e->hevc_bs.bits.log2_max_luma_transform_block_size_minus2 : 3)
                                      - h->log2_min_tb_minus2;
            h->depth_inter = e->hevc_bs.value ? e->hevc_bs.bits.max_max_transform_hierarchy_depth_inter : 3;
            h->depth_intra = e->hevc_bs.value ? e->hevc_bs.bits.max_max_transform_hierarchy_depth_intra : 3;
            h->amp = e->hevc_feat.value ? e->hevc_feat.bits.amp != 0 : 1;
            h->sao = e->hevc_feat.value ? e->hevc_feat.bits.sao != 0 : 0;
            h->strong_intra = e->hevc_feat.value ? e->hevc_feat.bits.strong_intra_smoothing != 0 : 0;
            h->cu_qp_delta = p->rc != PLH_RC_CQP;
        } else {
            h->coded_w = e->aw;
            h->coded_h = e->ah;
        }
    }
    e->params_dirty = 1;
    return &e->base;

fail:
    if (err && errlen) snprintf(err, errlen, "%s", e->base.err);
    va_destroy(&e->base);
    return NULL;
}

/* ---------- surfaces ---------- */

static int drm_to_va(uint32_t f, uint32_t *vaf, uint32_t *rt, int *rgb, int *is_10bit)
{
    *rgb = 1;
    *is_10bit = 0;
    *rt = VA_RT_FORMAT_RGB32;
    switch (f) {
    case DRM_FORMAT_XRGB8888: *vaf = VA_FOURCC_BGRX; return 0;
    case DRM_FORMAT_ARGB8888: *vaf = VA_FOURCC_BGRA; return 0;
    case DRM_FORMAT_XBGR8888: *vaf = VA_FOURCC_RGBX; return 0;
    case DRM_FORMAT_ABGR8888: *vaf = VA_FOURCC_RGBA; return 0;
    case DRM_FORMAT_NV12:
        *vaf = VA_FOURCC_NV12; *rt = VA_RT_FORMAT_YUV420; *rgb = 0; return 0;
    case DRM_FORMAT_P010:
        *vaf = VA_FOURCC_P010; *rt = VA_RT_FORMAT_YUV420_10; *rgb = 0; *is_10bit = 1; return 0;
    case DRM_FORMAT_ABGR2101010:
        *vaf = VA_FOURCC_A2B10G10R10; *rt = VA_RT_FORMAT_RGB32_10; *is_10bit = 1; return 0;
    case DRM_FORMAT_ARGB2101010:
        *vaf = VA_FOURCC_A2R10G10B10; *rt = VA_RT_FORMAT_RGB32_10; *is_10bit = 1; return 0;
    case DRM_FORMAT_XBGR2101010:
        *vaf = VA_FOURCC_X2B10G10R10; *rt = VA_RT_FORMAT_RGB32_10; *is_10bit = 1; return 0;
    case DRM_FORMAT_XRGB2101010:
        *vaf = VA_FOURCC_X2R10G10B10; *rt = VA_RT_FORMAT_RGB32_10; *is_10bit = 1; return 0;
    }
    return -1;
}

static plh_surface *va_import(plh_encoder *pe, const plh_dmabuf *b)
{
    va_enc *e = E(pe);
    if (!b || b->num_planes < 1 || b->num_planes > 4 ||
        b->width == 0 || b->height == 0 || b->width > 65535 || b->height > 65535) {
        plh_enc_seterr(pe, "vaapi: invalid DMA-BUF dimensions/planes (%ux%u, %d)",
                       b ? b->width : 0, b ? b->height : 0, b ? b->num_planes : 0);
        return NULL;
    }
    uint32_t vaf, rt;
    int rgb, is_10bit;
    if (drm_to_va(b->drm_fourcc, &vaf, &rt, &rgb, &is_10bit)) {
        plh_enc_seterr(pe, "vaapi: DRM format 0x%08x not supported", b->drm_fourcc);
        return NULL;
    }
    VADRMPRIMESurfaceDescriptor d;
    memset(&d, 0, sizeof d);
    d.fourcc = vaf;
    d.width = b->width;
    d.height = b->height;
    d.num_layers = 1;
    d.layers[0].drm_format = b->drm_fourcc;
    d.layers[0].num_planes = (uint32_t)b->num_planes;
    for (int i = 0; i < b->num_planes; i++) {
        if (b->fd[i] < 0) {
            plh_enc_seterr(pe, "vaapi: invalid DMA-BUF fd for plane %d", i);
            return NULL;
        }
        int obj = -1;
        for (uint32_t j = 0; j < d.num_objects; j++)
            if (d.objects[j].fd == b->fd[i]) obj = (int)j;
        if (obj < 0) {
            obj = (int)d.num_objects++;
            d.objects[obj].fd = b->fd[i];
            off_t sz = b->obj_size[i] ? (off_t)b->obj_size[i] : lseek(b->fd[i], 0, SEEK_END);
            d.objects[obj].size = sz > 0 ? (uint32_t)sz : 0;
            d.objects[obj].drm_format_modifier = b->modifier;
        }
        d.layers[0].object_index[i] = (uint32_t)obj;
        d.layers[0].offset[i] = b->offset[i];
        d.layers[0].pitch[i] = b->pitch[i];
    }
    VASurfaceAttrib sa[2] = {
        { .type = VASurfaceAttribMemoryType, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypeInteger,
                     .value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 } },
        { .type = VASurfaceAttribExternalBufferDescriptor, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypePointer, .value.p = &d } },
    };
    plh_surface *s = calloc(1, sizeof *s);
    if (!s) { plh_enc_seterr(pe, "vaapi: out of memory"); return NULL; }
    VAStatus st = vaCreateSurfaces(e->dpy, rt, b->width, b->height, &s->id, 1, sa, 2);
    if (st != VA_STATUS_SUCCESS) {
        plh_enc_seterr(pe, "vaapi: import DMA-BUF (fourcc 0x%08x, mod 0x%llx): %s",
                       b->drm_fourcc, (unsigned long long)b->modifier, vaErrorStr(st));
        free(s);
        return NULL;
    }
    s->rgb = rgb;
    s->is_10bit = is_10bit;
    s->fourcc = b->drm_fourcc;
    s->va_fourcc = vaf;
    s->w = b->width;
    s->h = b->height;
    return s;
}

static plh_surface *va_alloc_surface(plh_encoder *pe, uint32_t f)
{
    va_enc *e = E(pe);
    uint32_t vaf, rt;
    int rgb, is_10bit;
    if (drm_to_va(f, &vaf, &rt, &rgb, &is_10bit)) {
        plh_enc_seterr(pe, "vaapi: DRM format 0x%08x not supported", f);
        return NULL;
    }
    VASurfaceAttrib sa = { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                           .value = { .type = VAGenericValueTypeInteger, .value.i = (int)vaf } };
    plh_surface *s = calloc(1, sizeof *s);
    if (!s) { plh_enc_seterr(pe, "vaapi: out of memory"); return NULL; }
    VAStatus st = vaCreateSurfaces(e->dpy, rt, e->p.width, e->p.height, &s->id, 1, &sa, 1);
    if (st != VA_STATUS_SUCCESS) {
        plh_enc_seterr(pe, "vaapi: surface allocation: %s", vaErrorStr(st));
        free(s);
        return NULL;
    }
    s->rgb = rgb;
    s->is_10bit = is_10bit;
    s->fourcc = f;
    s->va_fourcc = vaf;
    s->w = e->p.width;
    s->h = e->p.height;
    return s;
}

static int find_image_format(VADisplay dpy, uint32_t vafourcc, VAImageFormat *out)
{
    int max = vaMaxNumImageFormats(dpy);
    if (max <= 0) return -1;
    VAImageFormat *fmts = calloc((size_t)max, sizeof *fmts);
    if (!fmts) return -1;
    int n = 0, found = 0;
    if (vaQueryImageFormats(dpy, fmts, &n) == VA_STATUS_SUCCESS) {
        for (int i = 0; i < n; i++) {
            if (fmts[i].fourcc == vafourcc) { *out = fmts[i]; found = 1; break; }
        }
    }
    free(fmts);
    return found ? 0 : -1;
}

static int va_upload(plh_encoder *pe, plh_surface *s, const void *const pl[2],
                     const uint32_t st[2])
{
    va_enc *e = E(pe);
    uint32_t bpp = s->rgb ? 4u : (s->is_10bit ? 2u : 1u);
    uint32_t uv_w = ((s->w + 1u) & ~1u) * (s->is_10bit ? 2u : 1u);
    uint32_t uv_h = (s->h + 1u) / 2u;
    if (!pl[0] || st[0] < s->w * bpp || (!s->rgb && (!pl[1] || st[1] < uv_w))) {
        plh_enc_seterr(pe, "vaapi: invalid upload plane or stride");
        return -1;
    }

    VAImage img;
    void *ptr = NULL;
    int derived = 1;
    VAStatus dst = vaDeriveImage(e->dpy, s->id, &img);
    if (dst != VA_STATUS_SUCCESS) {
        VAImageFormat fmt;
        if (find_image_format(e->dpy, s->va_fourcc, &fmt)) {
            plh_enc_seterr(pe, "vaapi: vaDeriveImage failed (%s) and no matching VAImageFormat",
                           vaErrorStr(dst));
            return -1;
        }
        VACHK(e, vaCreateImage(e->dpy, &fmt, (int)s->w, (int)s->h, &img));
        derived = 0;
    }
    if (vaMapBuffer(e->dpy, img.buf, &ptr) != VA_STATUS_SUCCESS) {
        vaDestroyImage(e->dpy, img.image_id);
        plh_enc_seterr(pe, "vaapi: vaMapBuffer(image) failed");
        return -1;
    }
    for (uint32_t y = 0; y < s->h; y++)
        memcpy((uint8_t *)ptr + img.offsets[0] + (size_t)y * img.pitches[0],
               (const uint8_t *)pl[0] + (size_t)y * st[0], (size_t)s->w * bpp);
    if (!s->rgb) {
        uint32_t copy_uv = img.pitches[1] < uv_w ? img.pitches[1] : uv_w;
        for (uint32_t y = 0; y < uv_h; y++)
            memcpy((uint8_t *)ptr + img.offsets[1] + (size_t)y * img.pitches[1],
                   (const uint8_t *)pl[1] + (size_t)y * st[1], copy_uv);
    }
    vaUnmapBuffer(e->dpy, img.buf);
    VAStatus pst = VA_STATUS_SUCCESS;
    if (!derived)
        pst = vaPutImage(e->dpy, s->id, img.image_id, 0, 0, s->w, s->h, 0, 0, s->w, s->h);
    vaDestroyImage(e->dpy, img.image_id);
    if (pst != VA_STATUS_SUCCESS) {
        plh_enc_seterr(pe, "vaapi: vaPutImage failed: %s", vaErrorStr(pst));
        return -1;
    }
    return 0;
fail:
    return -1;
}

static void va_release(plh_encoder *pe, plh_surface *s)
{
    vaDestroySurfaces(E(pe)->dpy, &s->id, 1);
    free(s);
}

/* ---------- encodage ---------- */

typedef struct { VABufferID ids[24]; int n; } buflist;

static int add_buf(va_enc *e, buflist *bl, VABufferType t, size_t sz, void *data)
{
    if (bl->n >= 24) return -1;
    VACHK(e, vaCreateBuffer(e->dpy, e->ctx, t, (unsigned)sz, 1, data, &bl->ids[bl->n]));
    bl->n++;
    return 0;
fail:
    return -1;
}

static int add_misc(va_enc *e, buflist *bl, VAEncMiscParameterType type, const void *payload, size_t sz)
{
    uint8_t buf[sizeof(VAEncMiscParameterBuffer) + 256];
    if (sz > 256) return -1;
    memset(buf, 0, sizeof buf);
    VAEncMiscParameterBuffer *m = (VAEncMiscParameterBuffer *)buf;
    m->type = type;
    memcpy(m->data, payload, sz);
    return add_buf(e, bl, VAEncMiscParameterBufferType, sizeof *m + sz, buf);
}

static int add_packed(va_enc *e, buflist *bl, uint32_t type, const uint8_t *data, uint32_t bits)
{
    VAEncPackedHeaderParameterBuffer ph = { .type = type, .bit_length = bits, .has_emulation_bytes = 1 };
    if (add_buf(e, bl, VAEncPackedHeaderParameterBufferType, sizeof ph, &ph)) return -1;
    return add_buf(e, bl, VAEncPackedHeaderDataBufferType, (bits + 7) / 8, (void *)data);
}

static int add_seq_header(va_enc *e, buflist *bl)
{
    uint8_t buf[512];
    if (e->has_packed_picture) {
        size_t n = plh_hdr_seq_only(&e->hdr, buf, sizeof buf);
        if (!n) { plh_enc_seterr(&e->base, "sequence header too long"); return -1; }
        if (add_packed(e, bl, VAEncPackedHeaderSequence, buf, (uint32_t)n * 8)) return -1;
        n = plh_hdr_picture(&e->hdr, buf, sizeof buf);
        if (!n) { plh_enc_seterr(&e->base, "picture header too long"); return -1; }
        return add_packed(e, bl, VAEncPackedHeaderPicture, buf, (uint32_t)n * 8);
    }
    size_t n = plh_hdr_sequence(&e->hdr, buf, sizeof buf);
    if (!n) { plh_enc_seterr(&e->base, "sequence header too long"); return -1; }
    return add_packed(e, bl, VAEncPackedHeaderSequence, buf, (uint32_t)n * 8);
}

static int add_slice_header(va_enc *e, buflist *bl, int idr, uint32_t frame_num, int32_t poc, int qpd)
{
    uint8_t buf[128];
    uint32_t bits = 0;
    size_t n = plh_hdr_slice(&e->hdr, idr, frame_num, poc, e->idr_count, qpd, buf, sizeof buf, &bits);
    if (!n) { plh_enc_seterr(&e->base, "slice header too long"); return -1; }
    return add_packed(e, bl, VAEncPackedHeaderSlice, buf, bits);
}

static int add_rc_params(va_enc *e, buflist *bl)
{
    const plh_enc_params *p = &e->p;
    VAEncMiscParameterFrameRate fr = { .framerate = (p->fps_den << 16) | p->fps_num };
    if (add_misc(e, bl, VAEncMiscParameterTypeFrameRate, &fr, sizeof fr)) return -1;
    if (p->rc != PLH_RC_CQP) {
        VAEncMiscParameterRateControl rc;
        memset(&rc, 0, sizeof rc);
        rc.bits_per_second = p->rc == PLH_RC_VBR ? p->peak_bitrate : p->bitrate;
        uint32_t tp = p->rc == PLH_RC_VBR
            ? (uint32_t)((uint64_t)p->bitrate * 100 / p->peak_bitrate) : 100;
        if (tp < 1) tp = 1;
        rc.target_percentage = tp;
        rc.window_size = 1000;
        rc.initial_qp = 0;
        rc.min_qp = p->min_qp;
        rc.max_qp = p->max_qp;
        if (add_misc(e, bl, VAEncMiscParameterTypeRateControl, &rc, sizeof rc)) return -1;
        VAEncMiscParameterHRD hrd = {
            .initial_buffer_fullness = (uint32_t)((uint64_t)p->vbv_size * 3 / 4),
            .buffer_size = p->vbv_size,
        };
        if (add_misc(e, bl, VAEncMiscParameterTypeHRD, &hrd, sizeof hrd)) return -1;
    }
    if (p->quality >= 0) {
        /* 0 = speed, 1 = balanced, 2 = quality.
         * Mesa radeonsi reads quality_level as a bit field (vlVaQualityBits:
         * bit0 valid_setting, bit1 vbaq_mode, bits2-3 preset_mode 0=speed 1=balance
         * 2=quality); other VA drivers: 1 = best quality ... 7 = fastest. */
        int qv = p->quality > 2 ? 2 : p->quality;
        uint32_t lvl = e->radeonsi ? (1u | ((uint32_t)qv << 2)) : (uint32_t)(qv == 2 ? 1 : qv == 1 ? 4 : 7);
        VAEncMiscParameterBufferQualityLevel q = { .quality_level = lvl };
        if (add_misc(e, bl, VAEncMiscParameterTypeQualityLevel, &q, sizeof q)) return -1;
    }
    return 0;
}

static int build_h264(va_enc *e, buflist *bl, VASurfaceID src, int idr, uint32_t fsi)
{
    (void)src;
    const plh_enc_params *p = &e->p;
    uint32_t mbw = e->aw / 16, mbh = e->ah / 16;
    VASurfaceID cur = e->recon[e->cur], ref = e->recon[e->cur ^ 1];
    uint32_t frame_num = fsi & 0xffff;     /* log2_max_frame_num = 16 */
    int32_t poc = (int32_t)(fsi * 2);      /* full POC; lsb in the header */
    double fps = (double)p->fps_num / p->fps_den;

    if (idr) {
        VAEncSequenceParameterBufferH264 sq;
        memset(&sq, 0, sizeof sq);
        sq.seq_parameter_set_id = 0;
        sq.level_idc = (uint8_t)h264_level(e->aw, e->ah, fps);
        sq.intra_period = p->idr_period;
        sq.intra_idr_period = p->idr_period;
        sq.ip_period = 1;
        sq.bits_per_second = p->rc == PLH_RC_CQP ? 0 : (p->rc == PLH_RC_VBR ? p->peak_bitrate : p->bitrate);
        sq.max_num_ref_frames = 1;
        sq.picture_width_in_mbs = (uint16_t)mbw;
        sq.picture_height_in_mbs = (uint16_t)mbh;
        sq.seq_fields.bits.chroma_format_idc = 1;
        sq.seq_fields.bits.frame_mbs_only_flag = 1;
        sq.seq_fields.bits.direct_8x8_inference_flag = 1;
        sq.seq_fields.bits.log2_max_frame_num_minus4 = 12;
        sq.seq_fields.bits.pic_order_cnt_type = 0;
        sq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 12;
        if (e->aw != p->width || e->ah != p->height) {
            sq.frame_cropping_flag = 1;
            sq.frame_crop_right_offset = (e->aw - p->width) / 2;
            sq.frame_crop_bottom_offset = (e->ah - p->height) / 2;
        }
        sq.vui_parameters_present_flag = 1;
        sq.vui_fields.bits.aspect_ratio_info_present_flag = 0;
        sq.vui_fields.bits.timing_info_present_flag = 1;
        sq.vui_fields.bits.fixed_frame_rate_flag = 1;
        sq.vui_fields.bits.bitstream_restriction_flag = 1;
        sq.vui_fields.bits.log2_max_mv_length_horizontal = 15;
        sq.vui_fields.bits.log2_max_mv_length_vertical = 15;
        sq.num_units_in_tick = p->fps_den;
        sq.time_scale = 2 * p->fps_num;
        if (add_buf(e, bl, VAEncSequenceParameterBufferType, sizeof sq, &sq)) return -1;
    }
    if (idr || e->params_dirty) {
        if (add_rc_params(e, bl)) return -1;
    }
    if (idr) e->hdr.init_qp = p->rc == PLH_RC_CQP ? (int)p->qp_i : 26;
    if (idr && add_seq_header(e, bl)) return -1;

    VAEncPictureParameterBufferH264 pp;
    memset(&pp, 0, sizeof pp);
    pp.CurrPic.picture_id = cur;
    pp.CurrPic.frame_idx = frame_num;
    pp.CurrPic.flags = 0;
    pp.CurrPic.TopFieldOrderCnt = poc;
    pp.CurrPic.BottomFieldOrderCnt = poc;
    for (int i = 0; i < 16; i++) {
        pp.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pp.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    VAPictureH264 refpic;
    memset(&refpic, 0, sizeof refpic);
    if (!idr) {
        refpic.picture_id = ref;
        refpic.frame_idx = (frame_num - 1) & 0xffff;
        refpic.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        refpic.TopFieldOrderCnt = refpic.BottomFieldOrderCnt = poc - 2;
        pp.ReferenceFrames[0] = refpic;
    }
    pp.coded_buf = e->coded;
    pp.pic_parameter_set_id = 0;
    pp.seq_parameter_set_id = 0;
    pp.frame_num = (uint16_t)frame_num;
    pp.pic_init_qp = (uint8_t)e->hdr.init_qp;
    pp.num_ref_idx_l0_active_minus1 = 0;
    pp.pic_fields.bits.idr_pic_flag = idr;
    pp.pic_fields.bits.reference_pic_flag = 1;
    pp.pic_fields.bits.entropy_coding_mode_flag = p->profile != PLH_PROFILE_H264_CB;
    pp.pic_fields.bits.transform_8x8_mode_flag = p->profile == PLH_PROFILE_H264_HIGH;
    pp.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    if (add_buf(e, bl, VAEncPictureParameterBufferType, sizeof pp, &pp)) return -1;

    VAEncSliceParameterBufferH264 sl;
    memset(&sl, 0, sizeof sl);
    sl.macroblock_address = 0;
    sl.num_macroblocks = mbw * mbh;
    sl.macroblock_info = VA_INVALID_ID;
    sl.slice_type = idr ? 2 : 0;   /* I : P */
    sl.pic_parameter_set_id = 0;
    sl.idr_pic_id = (uint16_t)e->idr_count;
    sl.pic_order_cnt_lsb = (uint16_t)poc;
    sl.direct_spatial_mv_pred_flag = 1;
    sl.num_ref_idx_l0_active_minus1 = 0;
    for (int i = 0; i < 32; i++) {
        sl.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        sl.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
        sl.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
        sl.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
    }
    if (!idr) sl.RefPicList0[0] = refpic;
    sl.slice_qp_delta = (int8_t)(p->rc == PLH_RC_CQP ? (int)(idr ? p->qp_i : p->qp_p) - e->hdr.init_qp : 0);
    if (add_slice_header(e, bl, idr, frame_num, poc, sl.slice_qp_delta)) return -1;
    if (add_buf(e, bl, VAEncSliceParameterBufferType, sizeof sl, &sl)) return -1;
    return 0;
}

static int build_hevc(va_enc *e, buflist *bl, int idr, uint32_t fsi)
{
    const plh_enc_params *p = &e->p;
    VASurfaceID cur = e->recon[e->cur], ref = e->recon[e->cur ^ 1];
    int32_t poc = (int32_t)fsi;   /* full POC; lsb in the header */
    double fps = (double)p->fps_num / p->fps_den;
    uint32_t log2_ctb = e->hevc_bs.value ? 3 + e->hevc_bs.bits.log2_max_coding_tree_block_size_minus3 : 5;
    uint32_t ctb = 1u << log2_ctb;
    uint32_t pw = e->hdr.coded_w, ph = e->hdr.coded_h;
    uint32_t nctu = ((pw + ctb - 1) / ctb) * ((ph + ctb - 1) / ctb);
    int sao = e->hevc_feat.value ? e->hevc_feat.bits.sao != 0 : 0;

    if (idr) {
        VAEncSequenceParameterBufferHEVC sq;
        memset(&sq, 0, sizeof sq);
        sq.general_profile_idc = e->is_10bit ? 2 : 1;
        sq.general_level_idc = (uint8_t)hevc_level(pw, ph, fps);
        sq.general_tier_flag = 0;
        sq.intra_period = p->idr_period;
        sq.intra_idr_period = p->idr_period;
        sq.ip_period = 1;
        sq.bits_per_second = p->rc == PLH_RC_CQP ? 0 : (p->rc == PLH_RC_VBR ? p->peak_bitrate : p->bitrate);
        sq.pic_width_in_luma_samples = (uint16_t)pw;
        sq.pic_height_in_luma_samples = (uint16_t)ph;
        sq.seq_fields.bits.chroma_format_idc = 1;
        sq.seq_fields.bits.bit_depth_luma_minus8 = e->is_10bit ? 2 : 0;
        sq.seq_fields.bits.bit_depth_chroma_minus8 = e->is_10bit ? 2 : 0;
        sq.seq_fields.bits.amp_enabled_flag = e->hevc_feat.value ? e->hevc_feat.bits.amp != 0 : 1;
        sq.seq_fields.bits.sample_adaptive_offset_enabled_flag = sao;
        sq.seq_fields.bits.strong_intra_smoothing_enabled_flag =
            e->hevc_feat.value ? e->hevc_feat.bits.strong_intra_smoothing != 0 : 0;
        sq.seq_fields.bits.sps_temporal_mvp_enabled_flag = 0;
        sq.seq_fields.bits.low_delay_seq = 1;
        sq.log2_min_luma_coding_block_size_minus3 =
            e->hevc_bs.value ? e->hevc_bs.bits.log2_min_luma_coding_block_size_minus3 : 0;
        sq.log2_diff_max_min_luma_coding_block_size =
            (uint8_t)(log2_ctb - 3 - sq.log2_min_luma_coding_block_size_minus3);
        sq.log2_min_transform_block_size_minus2 =
            e->hevc_bs.value ? e->hevc_bs.bits.log2_min_luma_transform_block_size_minus2 : 0;
        sq.log2_diff_max_min_transform_block_size = (uint8_t)
            ((e->hevc_bs.value ? e->hevc_bs.bits.log2_max_luma_transform_block_size_minus2 : 3)
             - sq.log2_min_transform_block_size_minus2);
        sq.max_transform_hierarchy_depth_inter =
            e->hevc_bs.value ? e->hevc_bs.bits.max_max_transform_hierarchy_depth_inter : 3;
        sq.max_transform_hierarchy_depth_intra =
            e->hevc_bs.value ? e->hevc_bs.bits.max_max_transform_hierarchy_depth_intra : 3;
        sq.vui_parameters_present_flag = 1;
        sq.vui_fields.bits.vui_timing_info_present_flag = 1;
        sq.vui_fields.bits.bitstream_restriction_flag = 1;
        sq.vui_fields.bits.motion_vectors_over_pic_boundaries_flag = 1;
        sq.vui_fields.bits.restricted_ref_pic_lists_flag = 1;
        sq.vui_fields.bits.log2_max_mv_length_horizontal = 15;
        sq.vui_fields.bits.log2_max_mv_length_vertical = 15;
        sq.vui_num_units_in_tick = p->fps_den;
        sq.vui_time_scale = p->fps_num;
        if (add_buf(e, bl, VAEncSequenceParameterBufferType, sizeof sq, &sq)) return -1;
    }
    if (idr || e->params_dirty) {
        if (add_rc_params(e, bl)) return -1;
    }
    if (idr) e->hdr.init_qp = p->rc == PLH_RC_CQP ? (int)p->qp_i : 26;
    if (idr && add_seq_header(e, bl)) return -1;

    VAEncPictureParameterBufferHEVC pp;
    memset(&pp, 0, sizeof pp);
    pp.decoded_curr_pic.picture_id = cur;
    pp.decoded_curr_pic.pic_order_cnt = poc;
    pp.decoded_curr_pic.flags = 0;
    for (int i = 0; i < 15; i++) {
        pp.reference_frames[i].picture_id = VA_INVALID_SURFACE;
        pp.reference_frames[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    VAPictureHEVC refpic = { .picture_id = ref, .pic_order_cnt = poc - 1,
                             .flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE };
    if (!idr) pp.reference_frames[0] = refpic;
    pp.coded_buf = e->coded;
    pp.collocated_ref_pic_index = 0xff;
    pp.last_picture = 0;
    pp.pic_init_qp = (uint8_t)e->hdr.init_qp;
    pp.diff_cu_qp_delta_depth = 0;
    pp.num_ref_idx_l0_default_active_minus1 = 0;
    pp.slice_pic_parameter_set_id = 0;
    pp.nal_unit_type = idr ? 19 /* IDR_W_RADL */ : 1 /* TRAIL_R */;
    pp.pic_fields.bits.idr_pic_flag = idr;
    pp.pic_fields.bits.coding_type = idr ? 1 : 2;
    pp.pic_fields.bits.reference_pic_flag = 1;
    pp.pic_fields.bits.cu_qp_delta_enabled_flag = p->rc != PLH_RC_CQP;
    pp.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1;
    if (add_buf(e, bl, VAEncPictureParameterBufferType, sizeof pp, &pp)) return -1;

    VAEncSliceParameterBufferHEVC sl;
    memset(&sl, 0, sizeof sl);
    sl.slice_segment_address = 0;
    sl.num_ctu_in_slice = nctu;
    sl.slice_type = idr ? 2 : 1;   /* I : P */
    sl.slice_pic_parameter_set_id = 0;
    sl.num_ref_idx_l0_active_minus1 = 0;
    for (int i = 0; i < 15; i++) {
        sl.ref_pic_list0[i].picture_id = VA_INVALID_SURFACE;
        sl.ref_pic_list0[i].flags = VA_PICTURE_HEVC_INVALID;
        sl.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
        sl.ref_pic_list1[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    if (!idr) sl.ref_pic_list0[0] = refpic;
    sl.max_num_merge_cand = 5;
    sl.slice_qp_delta = (int8_t)(p->rc == PLH_RC_CQP ? (int)(idr ? p->qp_i : p->qp_p) - e->hdr.init_qp : 0);
    sl.slice_fields.bits.last_slice_of_pic_flag = 1;
    sl.slice_fields.bits.slice_sao_luma_flag = sao;
    sl.slice_fields.bits.slice_sao_chroma_flag = sao;
    sl.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag = 1;
    if (add_slice_header(e, bl, idr, 0, poc, sl.slice_qp_delta)) return -1;
    if (add_buf(e, bl, VAEncSliceParameterBufferType, sizeof sl, &sl)) return -1;
    return 0;
}

#ifdef PLH_HAVE_VA_AV1_ENC
typedef struct { uint8_t b[256]; size_t bits; int ovf; } av1_bw;

static void av1_put(av1_bw *w, uint64_t v, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        if (w->bits >= sizeof w->b * 8) { w->ovf = 1; return; }
        size_t byte = w->bits >> 3;
        if ((w->bits & 7) == 0) w->b[byte] = 0;
        if ((v >> i) & 1u) w->b[byte] |= (uint8_t)(0x80 >> (w->bits & 7));
        w->bits++;
    }
}

static void av1_trailing(av1_bw *w)
{
    av1_put(w, 1, 1);
    while (w->bits & 7) av1_put(w, 0, 1);
}

static uint8_t av1_level(uint32_t w, uint32_t h, double fps)
{
    static const struct { uint8_t idx; uint64_t ps; double sr; } t[] = {
        { 0,   147456,    4423680.0 },
        { 4,   665856,   19975680.0 },
        { 8,  2359296,   70778880.0 },
        { 9,  2359296,  141557760.0 },
        { 12, 8912896,  267386880.0 },
        { 13, 8912896,  534773760.0 },
        { 14, 8912896, 1069547520.0 },
        { 16, 35651584, 1069547520.0 },
        { 17, 35651584, 2139095040.0 },
        { 18, 35651584, 4278190080.0 },
    };
    uint64_t ps = (uint64_t)w * h;
    double sr = ps * fps;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (ps <= t[i].ps && sr <= t[i].sr) return t[i].idx;
    return 18;
}

static int av1_bits_needed(uint32_t v)
{
    int n = 1;
    while (n < 16 && (v >> n)) n++;
    return n;
}

static size_t av1_pack_seq_obu(const va_enc *e, uint8_t *out, size_t cap)
{
    const plh_enc_params *p = &e->p;
    double fps = (double)p->fps_num / p->fps_den;
    uint8_t lvl = av1_level(p->width, p->height, fps);
    int wb = av1_bits_needed(p->width - 1);
    int hb = av1_bits_needed(p->height - 1);

    av1_bw w;
    memset(&w, 0, sizeof w);
    av1_put(&w, 0, 3);                      /* seq_profile = Main (0) */
    av1_put(&w, 0, 1);                      /* still_picture = 0 */
    av1_put(&w, 0, 1);                      /* reduced_still_picture_header = 0 */
    av1_put(&w, 0, 1);                      /* timing_info_present_flag = 0 */
    av1_put(&w, 0, 1);                      /* initial_display_delay_present_flag = 0 */
    av1_put(&w, 0, 5);                      /* operating_points_cnt_minus_1 = 0 */
    av1_put(&w, 0, 12);                     /* operating_point_idc[0] = 0 */
    av1_put(&w, lvl, 5);                    /* seq_level_idx[0] */
    if (lvl > 7) av1_put(&w, 0, 1);         /* seq_tier[0] = 0 */
    av1_put(&w, (uint64_t)(wb - 1), 4);     /* frame_width_bits_minus_1 */
    av1_put(&w, (uint64_t)(hb - 1), 4);     /* frame_height_bits_minus_1 */
    av1_put(&w, p->width - 1, wb);          /* max_frame_width_minus_1 */
    av1_put(&w, p->height - 1, hb);         /* max_frame_height_minus_1 */
    av1_put(&w, 0, 1);                      /* frame_id_numbers_present_flag = 0 */
    av1_put(&w, 0, 1);                      /* use_128x128_superblock = 0 (64x64) */
    av1_put(&w, 0, 1);                      /* enable_filter_intra = 0 */
    av1_put(&w, 0, 1);                      /* enable_intra_edge_filter = 0 */
    av1_put(&w, 0, 1);                      /* enable_interintra_compound = 0 */
    av1_put(&w, 0, 1);                      /* enable_masked_compound = 0 */
    av1_put(&w, 0, 1);                      /* enable_warped_motion = 0 */
    av1_put(&w, 0, 1);                      /* enable_dual_filter = 0 */
    av1_put(&w, 1, 1);                      /* enable_order_hint = 1 */
    av1_put(&w, 0, 1);                      /* enable_jnt_comp = 0 */
    av1_put(&w, 0, 1);                      /* enable_ref_frame_mvs = 0 */
    av1_put(&w, 0, 1);                      /* seq_choose_screen_content_tools = 0 */
    av1_put(&w, 0, 1);                      /* seq_force_screen_content_tools = 0 */
    av1_put(&w, 7, 3);                      /* order_hint_bits_minus_1 = 7 (8-bit) */
    av1_put(&w, 0, 1);                      /* enable_superres = 0 */
    av1_put(&w, 0, 1);                      /* enable_cdef = 0 */
    av1_put(&w, 0, 1);                      /* enable_restoration = 0 */
    /* color_config() */
    av1_put(&w, e->is_10bit ? 1u : 0u, 1);  /* high_bitdepth */
    av1_put(&w, 0, 1);                      /* mono_chrome = 0 */
    av1_put(&w, 1, 1);                      /* color_description_present_flag = 1 */
    av1_put(&w, e->is_10bit ? 9u : 1u, 8);  /* color_primaries (BT.2020 / BT.709) */
    av1_put(&w, e->is_10bit ? 16u : 1u, 8); /* transfer_characteristics (PQ / BT.709) */
    av1_put(&w, e->is_10bit ? 9u : 1u, 8);  /* matrix_coefficients (BT.2020 NCL / BT.709) */
    av1_put(&w, p->full_range ? 1u : 0u, 1);/* color_range */
    av1_put(&w, 0, 2);                      /* chroma_sample_position = UNKNOWN */
    av1_put(&w, 0, 1);                      /* separate_uv_delta_q = 0 */
    av1_put(&w, 0, 1);                      /* film_grain_params_present = 0 */
    av1_trailing(&w);

    size_t plen = w.bits / 8;
    if (w.ovf || plen == 0 || plen >= 128 || cap < plen + 2) return 0;
    out[0] = 0x0au; /* OBU_SEQUENCE_HEADER (1) | obu_has_size_field (1) */
    out[1] = (uint8_t)plen;
    memcpy(out + 2, w.b, plen);
    return plen + 2;
}

static size_t av1_pack_frame_hdr_obu(const va_enc *e, int idr, uint8_t order_hint,
                                     uint8_t base_qindex, uint8_t lf_level,
                                     uint32_t *bit_off_q, uint32_t *bit_off_lf,
                                     uint32_t *hdr_bits, uint8_t *out, size_t cap)
{
    uint32_t obu_sz_bytes = e->av1_ext2.value ? (e->av1_ext2.bits.obu_size_bytes_minus1 + 1u) : 4u;
    if (obu_sz_bytes < 1u) obu_sz_bytes = 1u;
    if (obu_sz_bytes > 4u) obu_sz_bytes = 4u;
    uint32_t prefix_bits = (1u + obu_sz_bytes) * 8u;

    av1_bw w;
    memset(&w, 0, sizeof w);
    av1_put(&w, 0, 1);                                  /* show_existing_frame = 0 */
    av1_put(&w, idr ? 0u : 1u, 2);                      /* frame_type: KEY=0, INTER=1 */
    av1_put(&w, 1, 1);                                  /* show_frame = 1 */
    if (!idr) av1_put(&w, 0, 1);                        /* error_resilient_mode = 0 */
    av1_put(&w, 0, 1);                                  /* disable_cdf_update = 0 */
    if (!idr) av1_put(&w, 0, 1);                        /* frame_size_override_flag = 0 */
    av1_put(&w, order_hint, 8);                         /* order_hint (8 bits) */
    if (!idr) {
        av1_put(&w, 0, 3);                              /* primary_ref_frame = 0 (LAST_FRAME) */
        av1_put(&w, 1u << e->cur, 8);                   /* refresh_frame_flags */
        av1_put(&w, 0, 1);                              /* frame_refs_short_signaling = 0 */
        for (int i = 0; i < 7; i++)
            av1_put(&w, (uint64_t)(e->cur ^ 1), 3);     /* ref_frame_idx[0..6] */
        av1_put(&w, 0, 1);                              /* allow_high_precision_mv = 0 */
        av1_put(&w, 0, 1);                              /* is_filter_switchable = 0 */
        av1_put(&w, 0, 2);                              /* interpolation_filter = EIGHTTAP */
        av1_put(&w, 0, 1);                              /* is_motion_mode_switchable = 0 */
    }
    av1_put(&w, 0, 1);                                  /* disable_frame_end_update_cdf = 0 */
    /* tile_info(): 1x1 single tile */
    av1_put(&w, 1, 1);                                  /* uniform_tile_spacing_flag = 1 */
    av1_put(&w, 0, 1);                                  /* increment_tile_cols_log2 = 0 */
    av1_put(&w, 0, 1);                                  /* increment_tile_rows_log2 = 0 */
    /* quantization_params() */
    *bit_off_q = prefix_bits + (uint32_t)w.bits;
    av1_put(&w, base_qindex, 8);                        /* base_q_idx */
    av1_put(&w, 0, 1);                                  /* DeltaQYDc delta_coded = 0 */
    av1_put(&w, 0, 1);                                  /* diff_uv_delta = 0 */
    av1_put(&w, 0, 1);                                  /* DeltaQUDc delta_coded = 0 */
    av1_put(&w, 0, 1);                                  /* DeltaQUAc delta_coded = 0 */
    av1_put(&w, 0, 1);                                  /* using_qmatrix = 0 */
    /* segmentation_params() */
    av1_put(&w, 0, 1);                                  /* segmentation_enabled = 0 */
    /* delta_q_params() */
    if (base_qindex > 0) av1_put(&w, 0, 1);             /* delta_q_present = 0 */
    /* loop_filter_params() */
    *bit_off_lf = prefix_bits + (uint32_t)w.bits;
    av1_put(&w, lf_level, 6);                           /* loop_filter_level[0] */
    av1_put(&w, lf_level, 6);                           /* loop_filter_level[1] */
    if (lf_level > 0) {
        av1_put(&w, lf_level, 6);                       /* loop_filter_level[2] */
        av1_put(&w, lf_level, 6);                       /* loop_filter_level[3] */
    }
    av1_put(&w, 0, 3);                                  /* loop_filter_sharpness = 0 */
    av1_put(&w, 0, 1);                                  /* loop_filter_delta_enabled = 0 */
    /* tx_mode */
    if (base_qindex > 0) av1_put(&w, 0, 1);             /* tx_mode_select = 0 (TX_MODE_LARGEST) */
    if (!idr) av1_put(&w, 0, 1);                        /* reference_select = 0 (SINGLE_REFERENCE) */
    av1_put(&w, 1, 1);                                  /* reduced_tx_set = 1 */
    if (!idr) av1_put(&w, 0, 7);                        /* global_motion_params: 7x is_global=0 */
    av1_trailing(&w);

    size_t plen = w.bits / 8;
    if (w.ovf || plen == 0 || cap < 1u + obu_sz_bytes + plen) return 0;
    out[0] = 0x1au; /* OBU_FRAME_HEADER (3) | obu_has_size_field (1) */
    for (uint32_t i = 0; i < obu_sz_bytes; i++) {
        uint8_t byte = (uint8_t)((plen >> (7u * i)) & 0x7fu);
        if (i + 1u < obu_sz_bytes) byte |= 0x80u;
        out[1u + i] = byte;
    }
    memcpy(out + 1u + obu_sz_bytes, w.b, plen);
    *hdr_bits = (uint32_t)((1u + obu_sz_bytes + plen) * 8u);
    return 1u + obu_sz_bytes + plen;
}

static int build_av1(va_enc *e, buflist *bl, int idr, uint32_t fsi)
{
    const plh_enc_params *p = &e->p;
    double fps = (double)p->fps_num / p->fps_den;
    uint8_t order_hint = (uint8_t)(fsi & 0xffu);
    uint8_t base_q = 128;
    if (p->rc == PLH_RC_CQP) {
        uint32_t q = (idr ? p->qp_i : p->qp_p) * 5u;
        base_q = (uint8_t)(q < 1u ? 1u : q > 255u ? 255u : q);
    }
    uint8_t lf_level = 10;

    if (idr) {
        VAEncSequenceParameterBufferAV1 sq;
        memset(&sq, 0, sizeof sq);
        sq.seq_profile = 0;
        sq.seq_level_idx = av1_level(p->width, p->height, fps);
        sq.seq_tier = 0;
        sq.hierarchical_flag = 0;
        sq.intra_period = p->idr_period;
        sq.ip_period = 1;
        sq.bits_per_second = p->rc == PLH_RC_CQP ? 0 : (p->rc == PLH_RC_VBR ? p->peak_bitrate : p->bitrate);
        sq.seq_fields.bits.still_picture = 0;
        sq.seq_fields.bits.use_128x128_superblock = 0;
        sq.seq_fields.bits.enable_order_hint = 1;
        sq.seq_fields.bits.enable_cdef = 0;
        sq.seq_fields.bits.enable_restoration = 0;
        sq.seq_fields.bits.bit_depth_minus8 = e->is_10bit ? 2 : 0;
        sq.seq_fields.bits.subsampling_x = 1;
        sq.seq_fields.bits.subsampling_y = 1;
        sq.seq_fields.bits.mono_chrome = 0;
        sq.order_hint_bits_minus_1 = 7;
        if (add_buf(e, bl, VAEncSequenceParameterBufferType, sizeof sq, &sq)) return -1;
    }
    if (idr || e->params_dirty) {
        if (add_rc_params(e, bl)) return -1;
    }
    if (idr && (e->av1_packed_headers & VA_ENC_PACKED_HEADER_SEQUENCE)) {
        uint8_t sobu[256];
        size_t n = av1_pack_seq_obu(e, sobu, sizeof sobu);
        if (!n) { plh_enc_seterr(&e->base, "vaapi: AV1 sequence OBU failed"); return -1; }
        VAEncPackedHeaderParameterBuffer ph = {
            .type = VAEncPackedHeaderAV1_SPS,
            .bit_length = (uint32_t)(n * 8u),
            .has_emulation_bytes = 0,
        };
        if (add_buf(e, bl, VAEncPackedHeaderParameterBufferType, sizeof ph, &ph)) return -1;
        if (add_buf(e, bl, VAEncPackedHeaderDataBufferType, n, sobu)) return -1;
    }

    uint32_t bit_off_q = 0, bit_off_lf = 0, hdr_bits = 0;
    uint8_t fhobu[256];
    size_t fhn = 0;
    if (e->av1_packed_headers & VA_ENC_PACKED_HEADER_PICTURE) {
        fhn = av1_pack_frame_hdr_obu(e, idr, order_hint, base_q, lf_level,
                                     &bit_off_q, &bit_off_lf, &hdr_bits, fhobu, sizeof fhobu);
        if (!fhn) { plh_enc_seterr(&e->base, "vaapi: AV1 frame header OBU failed"); return -1; }
    }

    VAEncPictureParameterBufferAV1 pp;
    memset(&pp, 0, sizeof pp);
    pp.frame_width_minus_1 = (uint16_t)(p->width - 1u);
    pp.frame_height_minus_1 = (uint16_t)(p->height - 1u);
    pp.reconstructed_frame = e->recon[e->cur];
    pp.coded_buf = e->coded;
    for (int i = 0; i < 8; i++) pp.reference_frames[i] = VA_INVALID_SURFACE;
    if (!idr) {
        pp.reference_frames[e->cur ^ 1] = e->recon[e->cur ^ 1];
        for (int i = 0; i < 7; i++) pp.ref_frame_idx[i] = (uint8_t)(e->cur ^ 1);
    }
    pp.primary_ref_frame = idr ? 7 : 0;
    pp.order_hint = order_hint;
    pp.refresh_frame_flags = idr ? 0xffu : (uint8_t)(1u << e->cur);
    if (!idr) pp.ref_frame_ctrl_l0.fields.search_idx0 = 1;
    pp.picture_flags.bits.frame_type = idr ? 0 : 1;
    pp.picture_flags.bits.reduced_tx_set = 1;
    pp.num_tile_groups_minus1 = 0;
    pp.filter_level[0] = lf_level;
    pp.filter_level[1] = lf_level;
    pp.filter_level_u = lf_level;
    pp.filter_level_v = lf_level;
    pp.superres_scale_denominator = 8;
    pp.base_qindex = base_q;
    pp.min_base_qindex = p->min_qp ? (uint8_t)(p->min_qp * 5u > 255u ? 255u : p->min_qp * 5u) : 1u;
    pp.max_base_qindex = p->max_qp ? (uint8_t)(p->max_qp * 5u > 255u ? 255u : p->max_qp * 5u) : 255u;
    pp.mode_control_flags.bits.tx_mode = 1;        /* TX_MODE_LARGEST */
    pp.mode_control_flags.bits.reference_mode = 0; /* SINGLE_REFERENCE */
    pp.tile_cols = 1;
    pp.tile_rows = 1;
    pp.width_in_sbs_minus_1[0] = (uint16_t)(((p->width + 63u) / 64u) - 1u);
    pp.height_in_sbs_minus_1[0] = (uint16_t)(((p->height + 63u) / 64u) - 1u);
    pp.tile_group_obu_hdr_info.bits.obu_has_size_field = 1;
    if (fhn && p->rc != PLH_RC_CQP) {
        pp.bit_offset_qindex = bit_off_q;
        pp.bit_offset_loopfilter_params = bit_off_lf;
        pp.byte_offset_frame_hdr_obu_size = 1;
        pp.size_in_bits_frame_hdr_obu = hdr_bits;
    }
    if (add_buf(e, bl, VAEncPictureParameterBufferType, sizeof pp, &pp)) return -1;

    if (fhn) {
        VAEncPackedHeaderParameterBuffer ph = {
            .type = VAEncPackedHeaderAV1_PPS,
            .bit_length = hdr_bits,
            .has_emulation_bytes = 0,
        };
        if (add_buf(e, bl, VAEncPackedHeaderParameterBufferType, sizeof ph, &ph)) return -1;
        if (add_buf(e, bl, VAEncPackedHeaderDataBufferType, fhn, fhobu)) return -1;
    }

    VAEncTileGroupBufferAV1 tg;
    memset(&tg, 0, sizeof tg);
    tg.tg_start = 0;
    tg.tg_end = 0;
    if (add_buf(e, bl, VAEncSliceParameterBufferType, sizeof tg, &tg)) return -1;
    return 0;
}
#endif

static int run_vpp(va_enc *e, plh_surface *in)
{
    if (e->vpp_ctx == VA_INVALID_ID) {
        plh_enc_seterr(&e->base, "vaapi: no VideoProc to convert input surface");
        return -1;
    }
    VAProcPipelineParameterBuffer pl;
    memset(&pl, 0, sizeof pl);
    VARectangle rin = { 0, 0, (uint16_t)in->w, (uint16_t)in->h };
    VARectangle rout = { 0, 0, (uint16_t)e->p.width, (uint16_t)e->p.height };
    pl.surface = in->id;
    pl.surface_region = &rin;
    pl.output_region = &rout;
    pl.output_background_color = 0xff000000;
    pl.surface_color_standard = in->is_10bit ? VAProcColorStandardBT2020 : VAProcColorStandardBT709;
    pl.output_color_standard = e->is_10bit ? VAProcColorStandardBT2020 : VAProcColorStandardBT709;
    pl.input_color_properties.color_range = in->rgb ? VA_SOURCE_RANGE_FULL
        : (e->p.full_range ? VA_SOURCE_RANGE_FULL : VA_SOURCE_RANGE_REDUCED);
    pl.output_color_properties.color_range = e->p.full_range ? VA_SOURCE_RANGE_FULL : VA_SOURCE_RANGE_REDUCED;
    VABufferID b = VA_INVALID_ID;
    int began = 0;
    VACHK(e, vaCreateBuffer(e->dpy, e->vpp_ctx, VAProcPipelineParameterBufferType, sizeof pl, 1, &pl, &b));
    VACHK(e, vaBeginPicture(e->dpy, e->vpp_ctx, e->nv12));
    began = 1;
    VACHK(e, vaRenderPicture(e->dpy, e->vpp_ctx, &b, 1));
    began = 0;
    VACHK(e, vaEndPicture(e->dpy, e->vpp_ctx));
    vaDestroyBuffer(e->dpy, b);
    return 0;
fail:
    if (began) vaEndPicture(e->dpy, e->vpp_ctx);
    if (b != VA_INVALID_ID) vaDestroyBuffer(e->dpy, b);
    return -1;
}

static int va_encode(plh_encoder *pe, plh_surface *in, uint64_t pts, unsigned flags,
                     plh_packet *out)
{
    va_enc *e = E(pe);
    buflist bl = { .n = 0 };
    void *seg_ptr = NULL;
    int began = 0;
    uint64_t t0 = plh_enc_now_ns();
    int idr = e->frame_index == 0 || (flags & PLH_ENC_FORCE_IDR) ||
              (e->p.idr_period && e->frames_since_idr >= e->p.idr_period);
    uint32_t fsi = idr ? 0 : e->frames_since_idr;

    VASurfaceID src = in->id;
    if (in->rgb || in->is_10bit != e->is_10bit) {
        if (run_vpp(e, in)) return -1;
        src = e->nv12;
    } else if (in->w != e->p.width || in->h != e->p.height) {
        plh_enc_seterr(pe, "vaapi: YUV input %ux%u does not match encoder %ux%u",
                       in->w, in->h, e->p.width, e->p.height);
        return -1;
    }

    int r;
    if (e->p.codec == PLH_CODEC_H264) r = build_h264(e, &bl, src, idr, fsi);
    else if (e->p.codec == PLH_CODEC_HEVC) r = build_hevc(e, &bl, idr, fsi);
#ifdef PLH_HAVE_VA_AV1_ENC
    else if (e->p.codec == PLH_CODEC_AV1) r = build_av1(e, &bl, idr, fsi);
#endif
    else { plh_enc_seterr(pe, "vaapi: unsupported codec"); r = -1; }
    if (r) goto fail;

    VACHK(e, vaBeginPicture(e->dpy, e->ctx, src));
    began = 1;
    VACHK(e, vaRenderPicture(e->dpy, e->ctx, bl.ids, bl.n));
    began = 0;
    VACHK(e, vaEndPicture(e->dpy, e->ctx));
    VACHK(e, vaSyncSurface(e->dpy, src));
    VACHK(e, vaMapBuffer(e->dpy, e->coded, &seg_ptr));

    size_t total = 0;
    for (VACodedBufferSegment *s = seg_ptr; s; s = s->next) {
        if (s->status & (VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK | VA_CODED_BUF_STATUS_BAD_BITSTREAM)) {
            uint32_t st = s->status;
            vaUnmapBuffer(e->dpy, e->coded);
            plh_enc_seterr(pe, "vaapi: coded buffer error (status 0x%x%s%s)", st,
                           (st & VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK) ? " slice_overflow" : "",
                           (st & VA_CODED_BUF_STATUS_BAD_BITSTREAM) ? " bad_bitstream" : "");
            goto fail;
        }
        total += s->size;
    }
    if (total > e->out_cap) {
        uint8_t *n = realloc(e->out, total);
        if (!n) { vaUnmapBuffer(e->dpy, e->coded); plh_enc_seterr(pe, "out of memory"); goto fail; }
        e->out = n;
        e->out_cap = total;
    }
    size_t off = 0;
    for (VACodedBufferSegment *s = seg_ptr; s; s = s->next) {
        memcpy(e->out + off, s->buf, s->size);
        off += s->size;
    }
    vaUnmapBuffer(e->dpy, e->coded);
    for (int i = 0; i < bl.n; i++) vaDestroyBuffer(e->dpy, bl.ids[i]);

    out->data = e->out;
    out->size = total;
    out->keyframe = idr;
    out->pts = pts;
    out->frame_index = e->frame_index;
    out->t_submit_ns = t0;
    out->t_done_ns = plh_enc_now_ns();

    if (idr) e->idr_count++;
    e->frame_index++;
    e->frames_since_idr = fsi + 1;
    e->params_dirty = 0;
    e->cur ^= 1;
    return 0;

fail:
    if (began) vaEndPicture(e->dpy, e->ctx);
    for (int i = 0; i < bl.n; i++) vaDestroyBuffer(e->dpy, bl.ids[i]);
    return -1;
}

static int va_set_bitrate(plh_encoder *pe, uint32_t br, uint32_t peak)
{
    va_enc *e = E(pe);
    if (e->p.rc == PLH_RC_CQP) {
        plh_enc_seterr(pe, "vaapi: cannot set bitrate in CQP mode");
        return -1;
    }
    if (!br) {
        plh_enc_seterr(pe, "vaapi: bitrate must be non-zero");
        return -1;
    }
    e->p.bitrate = br;
    e->p.peak_bitrate = peak >= br ? peak : br;
    uint64_t vbv = (uint64_t)br * e->p.fps_den * 4 / e->p.fps_num;
    if (vbv < 1) vbv = 1;
    if (vbv > UINT32_MAX) vbv = UINT32_MAX;
    e->p.vbv_size = (uint32_t)vbv;
    e->params_dirty = 1;
    return 0;
}

static int va_set_fps(plh_encoder *pe, uint32_t fps_num, uint32_t fps_den)
{
    va_enc *e = E(pe);
    if (fps_num < 1 || fps_num > 65535 || fps_den < 1 || fps_den > 65535) {
        plh_enc_seterr(pe, "vaapi: invalid frame rate (%u/%u)", fps_num, fps_den);
        return -1;
    }
    e->p.fps_num = fps_num;
    e->p.fps_den = fps_den;
    e->hdr.fps_num = fps_num;
    e->hdr.fps_den = fps_den;
    double fps = (double)fps_num / fps_den;
    if (e->p.codec == PLH_CODEC_H264)
        e->hdr.level_idc = h264_level(e->aw, e->ah, fps);
    else if (e->p.codec == PLH_CODEC_HEVC)
        e->hdr.level_idc = hevc_level(e->hdr.coded_w, e->hdr.coded_h, fps);
    if (e->p.rc != PLH_RC_CQP && e->vbv_auto) {
        uint64_t vbv = (uint64_t)e->p.bitrate * fps_den * 4 / fps_num;
        if (vbv < 1) vbv = 1;
        if (vbv > UINT32_MAX) vbv = UINT32_MAX;
        e->p.vbv_size = (uint32_t)vbv;
    }
    e->params_dirty = 1;
    return 0;
}

static int va_set_qp(plh_encoder *pe, uint32_t qp_i, uint32_t qp_p)
{
    va_enc *e = E(pe);
    if (qp_i > 51 || qp_p > 51) {
        plh_enc_seterr(pe, "vaapi: invalid QP (%u/%u)", qp_i, qp_p);
        return -1;
    }
    if (qp_i) e->p.qp_i = qp_i;
    if (qp_p) e->p.qp_p = qp_p;
    e->params_dirty = 1;
    return 0;
}

static int va_get_extradata(plh_encoder *pe, uint8_t *buf, size_t cap)
{
    va_enc *e = E(pe);
    uint8_t tmp[512];
    size_t n = 0;
#ifdef PLH_HAVE_VA_AV1_ENC
    if (e->p.codec == PLH_CODEC_AV1)
        n = av1_pack_seq_obu(e, tmp, sizeof tmp);
    else
#endif
        n = plh_hdr_sequence(&e->hdr, tmp, sizeof tmp);
    if (!n) {
        plh_enc_seterr(pe, "vaapi: failed to generate extradata");
        return -1;
    }
    if (buf) {
        if (n > cap) {
            plh_enc_seterr(pe, "vaapi: extradata buffer too small (%zu < %zu)", cap, n);
            return -1;
        }
        memcpy(buf, tmp, n);
    }
    return (int)n;
}

const struct plh_enc_backend plh_enc_backend_vaapi = {
    .name = "vaapi",
    .query_caps = va_query_caps,
    .create = va_create,
    .destroy = va_destroy,
    .import_dmabuf = va_import,
    .alloc_surface = va_alloc_surface,
    .upload = va_upload,
    .release_surface = va_release,
    .encode = va_encode,
    .set_bitrate = va_set_bitrate,
    .set_fps = va_set_fps,
    .set_qp = va_set_qp,
    .get_extradata = va_get_extradata,
};
