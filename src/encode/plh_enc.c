/* Backend selection and dispatch functions. */
#define _POSIX_C_SOURCE 200809L
#include "plh_enc_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const struct plh_enc_backend *const backends[] = {
    &plh_enc_backend_vaapi,
    /* order = auto priority: VA-API (AMD/Intel) -> NVENC -> [Vulkan Video: absent] -> software */
    &plh_enc_backend_nvenc,
    &plh_enc_backend_software,
};
#define NBACKENDS (sizeof backends / sizeof *backends)

uint64_t plh_enc_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void plh_enc_seterr(plh_encoder *e, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->err, sizeof e->err, fmt, ap);
    va_end(ap);
}

static const struct plh_enc_backend *find(const char *name)
{
    for (size_t i = 0; i < NBACKENDS; i++)
        if (!strcmp(backends[i]->name, name))
            return backends[i];
    return NULL;
}

int plh_enc_query_caps(const char *backend, const char *device, plh_enc_caps *caps)
{
    if (!caps)
        return -1;
    if (backend && strcmp(backend, "auto")) {
        const struct plh_enc_backend *b = find(backend);
        return b ? b->query_caps(device, caps) : -1;
    }
    for (size_t i = 0; i < NBACKENDS; i++)
        if (backends[i]->query_caps(device, caps) == 0)
            return 0;
    return -1;
}

plh_encoder *plh_enc_create(const char *backend, const char *device,
                            const plh_enc_params *p, char *err, size_t errlen)
{
    if (err && errlen)
        err[0] = 0;
    if (!p) {
        if (err && errlen) snprintf(err, errlen, "invalid encoder parameters");
        return NULL;
    }
    if (p->codec != PLH_CODEC_H264 && p->codec != PLH_CODEC_HEVC && p->codec != PLH_CODEC_AV1) {
        if (err && errlen) snprintf(err, errlen, "unsupported codec: %d", (int)p->codec);
        return NULL;
    }
    if (backend && strcmp(backend, "auto")) {
        const struct plh_enc_backend *b = find(backend);
        if (!b) {
            if (err && errlen) snprintf(err, errlen, "unknown backend: %s", backend);
            return NULL;
        }
        return b->create(device, p, err, errlen);
    }
    /* auto: first backend that accepts the parameters */
    char first_err[256] = "";
    char tmp_err[256] = "";
    for (size_t i = 0; i < NBACKENDS; i++) {
        tmp_err[0] = 0;
        plh_encoder *e = backends[i]->create(device, p, tmp_err, sizeof tmp_err);
        if (e)
            return e;
        if (!first_err[0] && tmp_err[0])
            snprintf(first_err, sizeof first_err, "%s", tmp_err);
    }
    if (err && errlen) {
        if (first_err[0] && tmp_err[0] && strcmp(first_err, tmp_err))
            snprintf(err, errlen, "%s (fallback: %s)", first_err, tmp_err);
        else
            snprintf(err, errlen, "%s", first_err[0] ? first_err : tmp_err);
    }
    return NULL;
}

void plh_enc_destroy(plh_encoder *e) { if (e && e->be && e->be->destroy) e->be->destroy(e); }

plh_surface *plh_enc_import_dmabuf(plh_encoder *e, const plh_dmabuf *b)
{ return (e && b && e->be->import_dmabuf) ? e->be->import_dmabuf(e, b) : NULL; }

plh_surface *plh_enc_alloc_surface(plh_encoder *e, uint32_t f)
{ return (e && e->be->alloc_surface) ? e->be->alloc_surface(e, f) : NULL; }

int plh_enc_upload(plh_encoder *e, plh_surface *s, const void *const pl[2],
                   const uint32_t st[2])
{ return (e && s && pl && st && e->be->upload) ? e->be->upload(e, s, pl, st) : -1; }

void plh_enc_release_surface(plh_encoder *e, plh_surface *s)
{ if (e && s && e->be->release_surface) e->be->release_surface(e, s); }

int plh_enc_encode(plh_encoder *e, plh_surface *in, uint64_t pts, unsigned flags,
                   plh_packet *out)
{ return (e && in && out && e->be->encode) ? e->be->encode(e, in, pts, flags, out) : -1; }

int plh_enc_set_bitrate(plh_encoder *e, uint32_t br, uint32_t peak)
{ return (e && e->be->set_bitrate) ? e->be->set_bitrate(e, br, peak) : -1; }

int plh_enc_set_fps(plh_encoder *e, uint32_t fps_num, uint32_t fps_den)
{ return (e && e->be->set_fps) ? e->be->set_fps(e, fps_num, fps_den) : -1; }

int plh_enc_set_qp(plh_encoder *e, uint32_t qp_i, uint32_t qp_p)
{ return (e && e->be->set_qp) ? e->be->set_qp(e, qp_i, qp_p) : -1; }

int plh_enc_get_extradata(plh_encoder *e, uint8_t *buf, size_t cap)
{ return (e && e->be->get_extradata) ? e->be->get_extradata(e, buf, cap) : -1; }

const char *plh_enc_backend_name(const plh_encoder *e) { return e ? e->be->name : ""; }
const char *plh_enc_last_error(const plh_encoder *e) { return e ? e->err : ""; }
