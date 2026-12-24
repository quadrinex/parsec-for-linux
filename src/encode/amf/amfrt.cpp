/*
 * amfrt64.dll (PE, mingw-w64) — implementation of the PUBLIC AMF API (SDK v1.5.3, MIT, headers
 * vendored in third_party/amf) on top of plh-bridge's encode service 0x02 (N3).
 * Owner: encodeur. Unknown components/properties return a clean AMF error.
 * Optional debug logging is enabled when PLH_AMF_LOG is set in the environment.
 *
 * Pixel path: D3D11 texture -> staging copy -> shm slot -> ENC_FRAME -> packet -> AMFBuffer.
 */
#include <windows.h>
#include <d3d11.h>
#include <atomic>
#include <climits>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../third_party/amf/core/Factory.h"
#include "../third_party/amf/core/Context.h"
#include "../third_party/amf/core/Surface.h"
#include "../third_party/amf/core/Buffer.h"
#include "../third_party/amf/core/Plane.h"
#include "../third_party/amf/core/Version.h"
#include "../third_party/amf/components/Component.h"
#include "../third_party/amf/components/VideoEncoderVCE.h"
#include "../third_party/amf/components/VideoEncoderHEVC.h"
#include "../third_party/amf/components/VideoEncoderAV1.h"

#include "../../bridge/client/plh_client.h"
#include "../proto/plh_proto_encode.h"

using namespace amf;

/* ------------------------------------------------------------------ log */
static std::mutex g_logmu;
static void alog(const char *fmt, ...)
{
    std::lock_guard<std::mutex> l(g_logmu);
    static FILE *f; static bool tried;
    if (!tried) {
        tried = true;
        const char *p = getenv("PLH_AMF_LOG");
        if (p && *p) f = fopen(p, "a");
    }
    if (!f) return;
    fprintf(f, "[%lu %lu] ", (unsigned long)GetCurrentProcessId(), (unsigned long)GetTickCount());
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fflush(f);
}
static std::string W8(const wchar_t *w)
{
    std::string s; if (!w) return "(null)";
    for (; *w; w++) s += (*w < 128) ? (char)*w : '?';
    return s;
}
static std::string vstr(const AMFVariantStruct *v)
{
    char b[96];
    switch (v->type) {
    case AMF_VARIANT_EMPTY: return "empty";
    case AMF_VARIANT_BOOL: return v->boolValue ? "true" : "false";
    case AMF_VARIANT_INT64: snprintf(b, sizeof b, "int64 %lld", (long long)v->int64Value); return b;
    case AMF_VARIANT_DOUBLE: snprintf(b, sizeof b, "double %g", v->doubleValue); return b;
    case AMF_VARIANT_SIZE: snprintf(b, sizeof b, "size %dx%d", v->sizeValue.width, v->sizeValue.height); return b;
    case AMF_VARIANT_RATE: snprintf(b, sizeof b, "rate %u/%u", v->rateValue.num, v->rateValue.den); return b;
    case AMF_VARIANT_RATIO: snprintf(b, sizeof b, "ratio %u/%u", v->ratioValue.num, v->ratioValue.den); return b;
    case AMF_VARIANT_WSTRING: return "wstr " + W8(v->wstringValue);
    case AMF_VARIANT_INTERFACE: return "interface";
    default: snprintf(b, sizeof b, "type %d", (int)v->type); return b;
    }
}
static bool same_iid(const AMFGuid &a, const AMFGuid &b) { return memcmp(&a, &b, sizeof a) == 0; }

static const GUID PLH_CAP_FRAME_TAG_GUID = PLH_CAP_FRAME_TAG_GUID_INIT;

static bool direct_capture_enabled()
{
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("PLH_AMF_DIRECT_CAPTURE");
        cached = (e && !strcmp(e, "0")) ? 0 : 1;
    }
    return cached != 0;
}

static AMFVariantStruct make_i64(amf_int64 v)
{
    AMFVariantStruct s; AMFVariantInit(&s);
    s.type = AMF_VARIANT_INT64; s.int64Value = v;
    return s;
}

static AMFVariantStruct make_bool(amf_bool v)
{
    AMFVariantStruct s; AMFVariantInit(&s);
    s.type = AMF_VARIANT_BOOL; s.boolValue = v;
    return s;
}

/* ---------------------------------------------------------- property storage */
struct PVal {
    AMFVariantStruct v;
    PVal() { AMFVariantInit(&v); }
    ~PVal() { AMFVariantClear(&v); }
    PVal(const PVal &o) { AMFVariantInit(&v); AMFVariantCopy(&v, &o.v); }
    PVal &operator=(const PVal &o)
    {
        if (this != &o) {
            AMFVariantStruct tmp; AMFVariantInit(&tmp);
            AMFVariantCopy(&tmp, &o.v);
            AMFVariantClear(&v);
            v = tmp;
        }
        return *this;
    }
    PVal(PVal &&o) noexcept : v(o.v) { AMFVariantInit(&o.v); }
    PVal &operator=(PVal &&o) noexcept
    {
        if (this != &o) { AMFVariantClear(&v); v = o.v; AMFVariantInit(&o.v); }
        return *this;
    }
};

struct Props {
    std::map<std::wstring, PVal> m;
    mutable std::mutex mu;

    AMF_RESULT set(const wchar_t *n, const AMFVariantStruct &val)
    {
        if (!n) return AMF_INVALID_POINTER;
        AMFVariantStruct src = val;
        if (src.type == AMF_VARIANT_STRING && !src.stringValue) src.stringValue = const_cast<char *>("");
        else if (src.type == AMF_VARIANT_WSTRING && !src.wstringValue) src.wstringValue = const_cast<wchar_t *>(L"");

        AMFVariantStruct tmp;
        AMFVariantInit(&tmp);
        AMF_RESULT r = AMFVariantCopy(&tmp, &src);
        if (r != AMF_OK) return r;

        AMFVariantStruct old;
        AMFVariantInit(&old);
        {
            std::lock_guard<std::mutex> l(mu);
            PVal &p = m[n];
            old = p.v;
            p.v = tmp;
        }
        AMFVariantClear(&old);
        return AMF_OK;
    }
    AMF_RESULT get(const wchar_t *n, AMFVariantStruct *out) const
    {
        if (!n || !out) return AMF_INVALID_POINTER;
        std::lock_guard<std::mutex> l(mu);
        auto it = m.find(n);
        if (it == m.end()) return AMF_NOT_FOUND;
        return AMFVariantCopy(out, &it->second.v);
    }
    bool has(const wchar_t *n) const
    {
        if (!n) return false;
        std::lock_guard<std::mutex> l(mu);
        return m.find(n) != m.end();
    }
    bool geti(const wchar_t *n, int64_t *o) const
    {
        if (!n || !o) return false;
        std::lock_guard<std::mutex> l(mu);
        auto it = m.find(n);
        if (it == m.end()) return false;
        const AMFVariantStruct &v = it->second.v;
        if (v.type == AMF_VARIANT_INT64) *o = v.int64Value;
        else if (v.type == AMF_VARIANT_BOOL) *o = v.boolValue ? 1 : 0;
        else return false;
        return true;
    }
    amf_size count() const
    {
        std::lock_guard<std::mutex> l(mu);
        return m.size();
    }
    AMF_RESULT get_at(amf_size i, wchar_t *name, amf_size ns, AMFVariantStruct *out) const
    {
        std::lock_guard<std::mutex> l(mu);
        if (i >= m.size()) return AMF_OUT_OF_RANGE;
        auto it = m.begin();
        std::advance(it, i);
        if (name && ns) {
            wcsncpy(name, it->first.c_str(), ns - 1);
            name[ns - 1] = 0;
        }
        if (out) return AMFVariantCopy(out, &it->second.v);
        return AMF_OK;
    }
    void clear()
    {
        std::map<std::wstring, PVal> old;
        {
            std::lock_guard<std::mutex> l(mu);
            old.swap(m);
        }
    }
    std::vector<std::pair<std::wstring, PVal>> snapshot() const
    {
        std::lock_guard<std::mutex> l(mu);
        std::vector<std::pair<std::wstring, PVal>> snap;
        snap.reserve(m.size());
        for (const auto &kv : m) snap.emplace_back(kv.first, kv.second);
        return snap;
    }
};

#define AMF_REFCOUNT() \
    std::atomic<long> rc_{1}; \
    amf_long AMF_STD_CALL Acquire() override { return ++rc_; } \
    amf_long AMF_STD_CALL Release() override { long r = --rc_; if (r == 0) delete this; return r; }

#define AMF_PS_IMPL() \
    Props props_; \
    AMF_RESULT AMF_STD_CALL SetProperty(const wchar_t *n, AMFVariantStruct v) override { return OnSet(n, v); } \
    AMF_RESULT AMF_STD_CALL GetProperty(const wchar_t *n, AMFVariantStruct *v) const override { return props_.get(n, v); } \
    amf_bool AMF_STD_CALL HasProperty(const wchar_t *n) const override { return props_.has(n); } \
    amf_size AMF_STD_CALL GetPropertyCount() const override { return props_.count(); } \
    AMF_RESULT AMF_STD_CALL GetPropertyAt(amf_size i, wchar_t *name, amf_size ns, AMFVariantStruct *v) const override { \
        return props_.get_at(i, name, ns, v); } \
    AMF_RESULT AMF_STD_CALL Clear() override { props_.clear(); return AMF_OK; } \
    AMF_RESULT AMF_STD_CALL AddTo(AMFPropertyStorage *d, amf_bool ow, amf_bool) const override { \
        if (!d) return AMF_INVALID_POINTER; \
        if (d == static_cast<const AMFPropertyStorage *>(this)) return AMF_OK; \
        auto snap = props_.snapshot(); \
        for (const auto &kv : snap) { \
            if (!ow && d->HasProperty(kv.first.c_str())) continue; \
            d->SetProperty(kv.first.c_str(), kv.second.v); \
        } \
        return AMF_OK; } \
    AMF_RESULT AMF_STD_CALL CopyTo(AMFPropertyStorage *d, amf_bool deep) const override { \
        if (!d) return AMF_INVALID_POINTER; \
        if (d == static_cast<const AMFPropertyStorage *>(this)) return AMF_OK; \
        d->Clear(); return AddTo(d, true, deep); } \
    void AMF_STD_CALL AddObserver(AMFPropertyStorageObserver *) override {} \
    void AMF_STD_CALL RemoveObserver(AMFPropertyStorageObserver *) override {}

#define AMF_PSX_IMPL() \
    AMF_PS_IMPL() \
    amf_size AMF_STD_CALL GetPropertiesInfoCount() const override { return 0; } \
    AMF_RESULT AMF_STD_CALL GetPropertyInfo(const wchar_t *, const AMFPropertyInfo **) const override { return AMF_NOT_FOUND; } \
    AMF_RESULT AMF_STD_CALL GetPropertyInfo(amf_size, const AMFPropertyInfo **) const override { return AMF_OUT_OF_RANGE; } \
    AMF_RESULT AMF_STD_CALL ValidateProperty(const wchar_t *, AMFVariantStruct v, AMFVariantStruct *o) const override { \
        if (o) return AMFVariantCopy(o, &v); \
        return AMF_OK; }

static bool amf_fmt_supported(AMF_SURFACE_FORMAT f)
{
    return f == AMF_SURFACE_NV12 || f == AMF_SURFACE_BGRA || f == AMF_SURFACE_RGBA ||
           f == AMF_SURFACE_P010 || f == AMF_SURFACE_R10G10B10A2;
}

static bool amf_fmt_semiplanar(AMF_SURFACE_FORMAT f)
{
    return f == AMF_SURFACE_NV12 || f == AMF_SURFACE_P010;
}

static int amf_fmt_bpp(AMF_SURFACE_FORMAT f)
{
    if (f == AMF_SURFACE_NV12) return 1;
    if (f == AMF_SURFACE_P010) return 2;
    return 4;
}

static const char *codec_tag(uint32_t c)
{
    if (c == PLH_ENC_CODEC_HEVC) return "HEVC";
    if (c == PLH_ENC_CODEC_AV1)  return "AV1";
    return "AVC";
}

static bool calc_host_surface_size(AMF_SURFACE_FORMAT f, amf_int32 w, amf_int32 h,
                                   amf_int32 hp, amf_int32 vp, size_t *out_sz, size_t *out_uv_off)
{
    if (w <= 0 || h <= 0 || vp < 0) return false;
    int bpp = amf_fmt_bpp(f);
    if ((int64_t)w > INT32_MAX / bpp) return false;
    int64_t min_hp = (int64_t)w * bpp;
    if (hp < min_hp) return false;
    int64_t vh = vp ? (int64_t)vp : (int64_t)h;
    if (vh < h) return false;
    uint64_t rows = amf_fmt_semiplanar(f)
        ? (uint64_t)vh + ((uint64_t)vh + 1u) / 2u
        : (uint64_t)vh;
    if ((uint64_t)hp > SIZE_MAX / rows) return false;
    *out_sz = (size_t)((uint64_t)hp * rows);
    if (out_uv_off) *out_uv_off = (size_t)((uint64_t)hp * (uint64_t)vh);
    return true;
}

/* ------------------------------------------------------------------- plane / surface / buffer */
struct PlaneImpl : AMFPlane {
    AMF_REFCOUNT()
    AMF_PLANE_TYPE type; void *ptr; int w, h, pitch, vpitch, px;
    PlaneImpl(AMF_PLANE_TYPE t, void *p, int w_, int h_, int pitch_, int px_, int vpitch_ = 0)
        : type(t), ptr(p), w(w_), h(h_), pitch(pitch_), vpitch(vpitch_ ? vpitch_ : h_), px(px_) {}
    AMF_RESULT AMF_STD_CALL QueryInterface(const AMFGuid &i, void **pp) override
    { if (!pp) return AMF_INVALID_POINTER; if (same_iid(i, AMFInterface::IID()) || same_iid(i, AMFPlane::IID())) { *pp = this; Acquire(); return AMF_OK; } *pp = NULL; return AMF_NO_INTERFACE; }
    AMF_PLANE_TYPE AMF_STD_CALL GetType() override { return type; }
    void *AMF_STD_CALL GetNative() override { return ptr; }
    amf_int32 AMF_STD_CALL GetPixelSizeInBytes() override { return px; }
    amf_int32 AMF_STD_CALL GetOffsetX() override { return 0; }
    amf_int32 AMF_STD_CALL GetOffsetY() override { return 0; }
    amf_int32 AMF_STD_CALL GetWidth() override { return w; }
    amf_int32 AMF_STD_CALL GetHeight() override { return h; }
    amf_int32 AMF_STD_CALL GetHPitch() override { return pitch; }
    amf_int32 AMF_STD_CALL GetVPitch() override { return vpitch; }
    bool AMF_STD_CALL IsTiled() override { return false; }
};

struct SurfaceImpl : AMFSurface {
    AMF_REFCOUNT()
    AMF_PS_IMPL()
    AMF_RESULT OnSet(const wchar_t *n, const AMFVariantStruct &v) { return props_.set(n, v); }
    AMF_MEMORY_TYPE mem; AMF_SURFACE_FORMAT fmt; int w, h;
    std::vector<uint8_t> host; int pitch = 0;           /* HOST */
    ID3D11Texture2D *tex = nullptr;                     /* DX11 */
    amf_pts pts = 0, dur = 0; AMF_FRAME_TYPE ftype = AMF_FRAME_UNKNOWN;
    std::vector<PlaneImpl *> planes;
    SurfaceImpl(AMF_MEMORY_TYPE m, AMF_SURFACE_FORMAT f, int w_, int h_) : mem(m), fmt(f), w(w_), h(h_) {}
    ~SurfaceImpl() { if (tex) tex->Release(); for (auto p : planes) p->Release(); }
    bool build_planes()
    {
        if (mem != AMF_MEMORY_HOST) return true;
        int bpp = amf_fmt_bpp(fmt);
        if (w <= 0 || h <= 0 || (int64_t)w > INT32_MAX / bpp) return false;
        int hp = w * bpp;
        size_t sz = 0, uv_off = 0;
        if (!calc_host_surface_size(fmt, w, h, hp, 0, &sz, &uv_off)) return false;
        pitch = hp;
        host.assign(sz, 0);
        if (amf_fmt_semiplanar(fmt)) {
            planes.push_back(new PlaneImpl(AMF_PLANE_Y, host.data(), w, h, pitch, bpp, h));
            planes.push_back(new PlaneImpl(AMF_PLANE_UV, host.data() + uv_off, (w + 1) / 2, (h + 1) / 2, pitch, bpp * 2, (h + 1) / 2));
        } else {
            planes.push_back(new PlaneImpl(AMF_PLANE_PACKED, host.data(), w, h, pitch, 4, h));
        }
        return true;
    }
    AMF_RESULT AMF_STD_CALL QueryInterface(const AMFGuid &i, void **pp) override
    {
        if (!pp) return AMF_INVALID_POINTER;
        if (same_iid(i, AMFInterface::IID()) || same_iid(i, AMFPropertyStorage::IID()) || same_iid(i, AMFData::IID()) || same_iid(i, AMFSurface::IID())) { *pp = this; Acquire(); return AMF_OK; }
        *pp = NULL; return AMF_NO_INTERFACE;
    }
    AMF_MEMORY_TYPE AMF_STD_CALL GetMemoryType() override { return mem; }
    AMF_RESULT AMF_STD_CALL Duplicate(AMF_MEMORY_TYPE, AMFData **) override { return AMF_NOT_SUPPORTED; }
    AMF_RESULT AMF_STD_CALL Convert(AMF_MEMORY_TYPE t) override { return t == mem ? AMF_OK : AMF_NOT_SUPPORTED; }
    AMF_RESULT AMF_STD_CALL Interop(AMF_MEMORY_TYPE t) override { return t == mem ? AMF_OK : AMF_NOT_SUPPORTED; }
    AMF_DATA_TYPE AMF_STD_CALL GetDataType() override { return AMF_DATA_SURFACE; }
    amf_bool AMF_STD_CALL IsReusable() override { return true; }
    void AMF_STD_CALL SetPts(amf_pts p) override { pts = p; }
    amf_pts AMF_STD_CALL GetPts() override { return pts; }
    void AMF_STD_CALL SetDuration(amf_pts d) override { dur = d; }
    amf_pts AMF_STD_CALL GetDuration() override { return dur; }
    AMF_SURFACE_FORMAT AMF_STD_CALL GetFormat() override { return fmt; }
    amf_size AMF_STD_CALL GetPlanesCount() override { return planes.size(); }
    AMFPlane *AMF_STD_CALL GetPlaneAt(amf_size i) override { return i < planes.size() ? planes[i] : nullptr; }
    AMFPlane *AMF_STD_CALL GetPlane(AMF_PLANE_TYPE t) override { for (auto p : planes) if (p->type == t) return p; return nullptr; }
    AMF_FRAME_TYPE AMF_STD_CALL GetFrameType() override { return ftype; }
    void AMF_STD_CALL SetFrameType(AMF_FRAME_TYPE t) override { ftype = t; }
    AMF_RESULT AMF_STD_CALL SetCrop(amf_int32, amf_int32, amf_int32, amf_int32) override { return AMF_OK; }
    AMF_RESULT AMF_STD_CALL CopySurfaceRegion(AMFSurface *, amf_int32, amf_int32, amf_int32, amf_int32, amf_int32, amf_int32) override { return AMF_NOT_SUPPORTED; }
    void AMF_STD_CALL AddObserver(AMFSurfaceObserver *) override {}
    void AMF_STD_CALL RemoveObserver(AMFSurfaceObserver *) override {}
};

struct BufferImpl : AMFBuffer {
    AMF_REFCOUNT()
    AMF_PS_IMPL()
    AMF_RESULT OnSet(const wchar_t *n, const AMFVariantStruct &v) { return props_.set(n, v); }
    std::vector<uint8_t> data; amf_pts pts = 0, dur = 0;
    AMF_RESULT AMF_STD_CALL QueryInterface(const AMFGuid &i, void **pp) override
    {
        if (!pp) return AMF_INVALID_POINTER;
        if (same_iid(i, AMFInterface::IID()) || same_iid(i, AMFPropertyStorage::IID()) || same_iid(i, AMFData::IID()) || same_iid(i, AMFBuffer::IID())) { *pp = this; Acquire(); return AMF_OK; }
        *pp = NULL; return AMF_NO_INTERFACE;
    }
    AMF_MEMORY_TYPE AMF_STD_CALL GetMemoryType() override { return AMF_MEMORY_HOST; }
    AMF_RESULT AMF_STD_CALL Duplicate(AMF_MEMORY_TYPE t, AMFData **pp) override
    {
        if (t != AMF_MEMORY_HOST || !pp) return AMF_NOT_SUPPORTED;
        BufferImpl *b = new BufferImpl; b->data = data; b->pts = pts; b->dur = dur; *pp = b; return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL Convert(AMF_MEMORY_TYPE t) override { return t == AMF_MEMORY_HOST ? AMF_OK : AMF_NOT_SUPPORTED; }
    AMF_RESULT AMF_STD_CALL Interop(AMF_MEMORY_TYPE t) override { return t == AMF_MEMORY_HOST ? AMF_OK : AMF_NOT_SUPPORTED; }
    AMF_DATA_TYPE AMF_STD_CALL GetDataType() override { return AMF_DATA_BUFFER; }
    amf_bool AMF_STD_CALL IsReusable() override { return true; }
    void AMF_STD_CALL SetPts(amf_pts p) override { pts = p; }
    amf_pts AMF_STD_CALL GetPts() override { return pts; }
    void AMF_STD_CALL SetDuration(amf_pts d) override { dur = d; }
    amf_pts AMF_STD_CALL GetDuration() override { return dur; }
    AMF_RESULT AMF_STD_CALL SetSize(amf_size n) override { data.resize(n); return AMF_OK; }
    amf_size AMF_STD_CALL GetSize() override { return data.size(); }
    void *AMF_STD_CALL GetNative() override { return data.data(); }
    void AMF_STD_CALL AddObserver(AMFBufferObserver *) override {}
    void AMF_STD_CALL RemoveObserver(AMFBufferObserver *) override {}
};

/* ------------------------------------------------------------------- caps */
struct IOCapsImpl : AMFIOCaps {
    AMF_REFCOUNT()
    amf_int32 min_w, max_w, min_h, max_h;
    std::vector<std::pair<AMF_SURFACE_FORMAT, amf_bool>> formats;
    std::vector<std::pair<AMF_MEMORY_TYPE, amf_bool>> mem_types;

    IOCapsImpl(amf_int32 mw, amf_int32 mh,
               std::vector<std::pair<AMF_SURFACE_FORMAT, amf_bool>> fmts,
               std::vector<std::pair<AMF_MEMORY_TYPE, amf_bool>> mems)
        : min_w(16), max_w(mw), min_h(16), max_h(mh),
          formats(std::move(fmts)), mem_types(std::move(mems)) {}

    AMF_RESULT AMF_STD_CALL QueryInterface(const AMFGuid &i, void **pp) override
    {
        if (!pp) return AMF_INVALID_POINTER;
        if (same_iid(i, AMFInterface::IID())) { *pp = this; Acquire(); return AMF_OK; }
        *pp = nullptr; return AMF_NO_INTERFACE;
    }
    void AMF_STD_CALL GetWidthRange(amf_int32 *lo, amf_int32 *hi) const override
    { if (lo) *lo = min_w; if (hi) *hi = max_w; }
    void AMF_STD_CALL GetHeightRange(amf_int32 *lo, amf_int32 *hi) const override
    { if (lo) *lo = min_h; if (hi) *hi = max_h; }
    amf_int32 AMF_STD_CALL GetVertAlign() const override { return 16; }
    amf_int32 AMF_STD_CALL GetNumOfFormats() const override { return (amf_int32)formats.size(); }
    AMF_RESULT AMF_STD_CALL GetFormatAt(amf_int32 index, AMF_SURFACE_FORMAT *format, amf_bool *native) const override
    {
        if (index < 0 || (size_t)index >= formats.size()) return AMF_OUT_OF_RANGE;
        if (format) *format = formats[(size_t)index].first;
        if (native) *native = formats[(size_t)index].second;
        return AMF_OK;
    }
    amf_int32 AMF_STD_CALL GetNumOfMemoryTypes() const override { return (amf_int32)mem_types.size(); }
    AMF_RESULT AMF_STD_CALL GetMemoryTypeAt(amf_int32 index, AMF_MEMORY_TYPE *memType, amf_bool *native) const override
    {
        if (index < 0 || (size_t)index >= mem_types.size()) return AMF_OUT_OF_RANGE;
        if (memType) *memType = mem_types[(size_t)index].first;
        if (native) *native = mem_types[(size_t)index].second;
        return AMF_OK;
    }
    amf_bool AMF_STD_CALL IsInterlacedSupported() const override { return false; }
};

struct CapsImpl : AMFCaps {
    AMF_REFCOUNT()
    AMF_PS_IMPL()
    AMF_RESULT OnSet(const wchar_t *n, const AMFVariantStruct &v) { return props_.set(n, v); }

    AMF_ACCELERATION_TYPE accel;
    IOCapsImpl *in_caps = nullptr;
    IOCapsImpl *out_caps = nullptr;

    CapsImpl(uint32_t codec, const struct plh_enc_caps_reply &cr)
    {
        uint32_t codec_bit = 1u << codec;
        if (!(cr.codecs & codec_bit)) accel = AMF_ACCEL_NOT_SUPPORTED;
        else if (!strcmp(cr.backend, "software")) accel = AMF_ACCEL_SOFTWARE;
        else accel = AMF_ACCEL_HARDWARE;

        uint32_t mw = codec == PLH_ENC_CODEC_HEVC ? cr.hevc_max_w :
                      codec == PLH_ENC_CODEC_AV1  ? cr.av1_max_w  : cr.h264_max_w;
        uint32_t mh = codec == PLH_ENC_CODEC_HEVC ? cr.hevc_max_h :
                      codec == PLH_ENC_CODEC_AV1  ? cr.av1_max_h  : cr.h264_max_h;
        if (!mw) mw = 4096;
        if (!mh) mh = 4096;

        std::vector<std::pair<AMF_SURFACE_FORMAT, amf_bool>> fmts;
        fmts.emplace_back(AMF_SURFACE_NV12, true);
        if (cr.input_formats & (1u << PLH_FMT_BGRA8)) fmts.emplace_back(AMF_SURFACE_BGRA, true);
        if (cr.input_formats & (1u << PLH_FMT_RGBA8)) fmts.emplace_back(AMF_SURFACE_RGBA, true);
        if (cr.input_formats & (1u << PLH_FMT_P010)) fmts.emplace_back(AMF_SURFACE_P010, true);
        if (cr.input_formats & (1u << PLH_FMT_RGBA10)) fmts.emplace_back(AMF_SURFACE_R10G10B10A2, true);

        std::vector<std::pair<AMF_MEMORY_TYPE, amf_bool>> in_mems = {
            { AMF_MEMORY_DX11, true },
            { AMF_MEMORY_HOST, false },
        };
        std::vector<std::pair<AMF_MEMORY_TYPE, amf_bool>> out_mems = {
            { AMF_MEMORY_HOST, true },
        };

        in_caps = new IOCapsImpl((amf_int32)mw, (amf_int32)mh, fmts, in_mems);
        out_caps = new IOCapsImpl((amf_int32)mw, (amf_int32)mh, {}, out_mems);

        AMF_ACCELERATION_TYPE csc = (accel == AMF_ACCEL_HARDWARE) ? AMF_ACCEL_GPU : AMF_ACCEL_SOFTWARE;
        if (codec == PLH_ENC_CODEC_HEVC) {
            bool has_10bit = (cr.input_formats & (1u << PLH_FMT_P010)) != 0;
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_BITRATE, make_i64(100000000));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_NUM_OF_STREAMS, make_i64(4));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_PROFILE,
                       make_i64(has_10bit ? AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10 : AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_TIER, make_i64(AMF_VIDEO_ENCODER_HEVC_TIER_MAIN));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_LEVEL, make_i64(AMF_LEVEL_6_2));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_MIN_REFERENCE_FRAMES, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_REFERENCE_FRAMES, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_MAX_TEMPORAL_LAYERS, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_NUM_OF_HW_INSTANCES, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_HEVC_CAP_COLOR_CONVERSION, make_i64(csc));
        } else if (codec == PLH_ENC_CODEC_AV1) {
            props_.set(AMF_VIDEO_ENCODER_AV1_CAP_MAX_BITRATE, make_i64(100000000));
            props_.set(AMF_VIDEO_ENCODER_AV1_CAP_MAX_PROFILE, make_i64(AMF_VIDEO_ENCODER_AV1_PROFILE_MAIN));
            props_.set(AMF_VIDEO_ENCODER_AV1_CAP_MAX_LEVEL, make_i64(AMF_VIDEO_ENCODER_AV1_LEVEL_6_2));
            props_.set(AMF_VIDEO_ENCODER_AV1_CAP_BFRAMES, make_bool(false));
            props_.set(AMF_VIDEO_ENCODER_AV1_CAP_MAX_NUM_TEMPORAL_LAYERS, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_AV1_CAP_NUM_OF_HW_INSTANCES, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_AV1_CAP_COLOR_CONVERSION, make_i64(csc));
        } else {
            props_.set(AMF_VIDEO_ENCODER_CAP_MAX_BITRATE, make_i64(100000000));
            props_.set(AMF_VIDEO_ENCODER_CAP_NUM_OF_STREAMS, make_i64(4));
            props_.set(AMF_VIDEO_ENCODER_CAP_MAX_PROFILE, make_i64(AMF_VIDEO_ENCODER_PROFILE_HIGH));
            props_.set(AMF_VIDEO_ENCODER_CAP_MAX_LEVEL, make_i64(AMF_H264_LEVEL__6_2));
            props_.set(AMF_VIDEO_ENCODER_CAP_BFRAMES, make_bool(false));
            props_.set(AMF_VIDEO_ENCODER_CAP_MIN_REFERENCE_FRAMES, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_CAP_MAX_REFERENCE_FRAMES, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_CAP_MAX_TEMPORAL_LAYERS, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_CAP_NUM_OF_HW_INSTANCES, make_i64(1));
            props_.set(AMF_VIDEO_ENCODER_CAP_COLOR_CONVERSION, make_i64(csc));
        }
    }
    ~CapsImpl()
    {
        if (in_caps) in_caps->Release();
        if (out_caps) out_caps->Release();
    }

    AMF_RESULT AMF_STD_CALL QueryInterface(const AMFGuid &i, void **pp) override
    {
        if (!pp) return AMF_INVALID_POINTER;
        if (same_iid(i, AMFInterface::IID()) || same_iid(i, AMFPropertyStorage::IID())) { *pp = this; Acquire(); return AMF_OK; }
        *pp = nullptr; return AMF_NO_INTERFACE;
    }
    AMF_ACCELERATION_TYPE AMF_STD_CALL GetAccelerationType() const override { return accel; }
    AMF_RESULT AMF_STD_CALL GetInputCaps(AMFIOCaps **input) override
    {
        if (!input) return AMF_INVALID_POINTER;
        *input = in_caps;
        if (in_caps) in_caps->Acquire();
        return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL GetOutputCaps(AMFIOCaps **output) override
    {
        if (!output) return AMF_INVALID_POINTER;
        *output = out_caps;
        if (out_caps) out_caps->Acquire();
        return AMF_OK;
    }
};

/* ---------------------------------------------------------------- encoder component */
struct Context;

struct Encoder : AMFComponent {
    AMF_REFCOUNT()
    AMF_PSX_IMPL()
    Context *ctx; uint32_t codec; std::recursive_mutex mu;
    struct plh_conn *conn = nullptr; bool open = false, drained = false;
    uint32_t sid = 0; struct plh_enc_open_reply orp; struct plh_shm_map shm; bool shm_ok = false;
    int w = 0, h = 0; AMF_SURFACE_FORMAT fmt = AMF_SURFACE_UNKNOWN;
    std::deque<BufferImpl *> out;
    ID3D11Texture2D *stage[2] = { nullptr, nullptr };
    ID3D11Device *stage_dev[2] = { nullptr, nullptr };
    D3D11_TEXTURE2D_DESC stage_desc[2] = {};
    int stage_idx = 0;
    uint64_t nframes = 0;

    Encoder(Context *c, uint32_t codec_);
    ~Encoder();
    AMF_RESULT OnSet(const wchar_t *n, const AMFVariantStruct &v)
    {
        alog("%s SetProperty %s = %s", codec_tag(codec), W8(n).c_str(), vstr(&v).c_str());
        AMF_RESULT r = props_.set(n, v);
        if (r == AMF_OK && n) apply_live(n, v);
        return r;
    }
    void apply_live(const wchar_t *n, const AMFVariantStruct &v);
    /* read a property by "base" name (Hevc / Av1 prefix handled) */
    bool geti(const wchar_t *base, int64_t *o)
    {
        std::wstring b = base;
        if (codec == PLH_ENC_CODEC_HEVC && props_.geti((L"Hevc" + b).c_str(), o)) return true;
        if (codec == PLH_ENC_CODEC_AV1  && props_.geti((L"Av1" + b).c_str(), o)) return true;
        if (props_.geti(b.c_str(), o)) return true;
        if (codec != PLH_ENC_CODEC_HEVC && props_.geti((L"Hevc" + b).c_str(), o)) return true;
        if (codec != PLH_ENC_CODEC_AV1  && props_.geti((L"Av1" + b).c_str(), o)) return true;
        return false;
    }
    bool getv(const wchar_t *base, AMFVariantStruct *v)
    {
        std::wstring b = base;
        if (codec == PLH_ENC_CODEC_HEVC && props_.get((L"Hevc" + b).c_str(), v) == AMF_OK) return true;
        if (codec == PLH_ENC_CODEC_AV1  && props_.get((L"Av1" + b).c_str(), v) == AMF_OK) return true;
        if (props_.get(b.c_str(), v) == AMF_OK) return true;
        if (codec != PLH_ENC_CODEC_HEVC && props_.get((L"Hevc" + b).c_str(), v) == AMF_OK) return true;
        if (codec != PLH_ENC_CODEC_AV1  && props_.get((L"Av1" + b).c_str(), v) == AMF_OK) return true;
        return false;
    }

    AMF_RESULT AMF_STD_CALL QueryInterface(const AMFGuid &i, void **pp) override
    {
        if (!pp) return AMF_INVALID_POINTER;
        if (same_iid(i, AMFInterface::IID()) || same_iid(i, AMFPropertyStorage::IID()) || same_iid(i, AMFPropertyStorageEx::IID()) || same_iid(i, AMFComponent::IID())) { *pp = this; Acquire(); return AMF_OK; }
        alog("Encoder::QueryInterface unknown IID %08x", (unsigned)i.data1);
        *pp = NULL; return AMF_NO_INTERFACE;
    }
    AMF_RESULT AMF_STD_CALL Init(AMF_SURFACE_FORMAT format, amf_int32 width, amf_int32 height) override;
    AMF_RESULT AMF_STD_CALL ReInit(amf_int32 width, amf_int32 height) override;
    AMF_RESULT AMF_STD_CALL Terminate() override;
    AMF_RESULT AMF_STD_CALL Drain() override { alog("Drain"); std::lock_guard<std::recursive_mutex> l(mu); drained = true; return AMF_OK; }
    AMF_RESULT AMF_STD_CALL Flush() override { alog("Flush"); std::lock_guard<std::recursive_mutex> l(mu); for (auto b : out) b->Release(); out.clear(); drained = false; return AMF_OK; }
    AMF_RESULT AMF_STD_CALL SubmitInput(AMFData *d) override;
    AMF_RESULT AMF_STD_CALL QueryOutput(AMFData **pp) override;
    AMFContext *AMF_STD_CALL GetContext() override;
    AMF_RESULT AMF_STD_CALL SetOutputDataAllocatorCB(AMFDataAllocatorCB *) override { return AMF_NOT_SUPPORTED; }
    AMF_RESULT AMF_STD_CALL GetCaps(AMFCaps **pp) override;
    AMF_RESULT AMF_STD_CALL Optimize(AMFComponentOptimizationCallback *) override { return AMF_OK; }
    void close_session();
    AMF_RESULT read_texture(SurfaceImpl *s, uint8_t *slot, uint32_t stride, uint64_t *uvoff, uint32_t *pf, uint32_t *rw, uint32_t *rh);
};

/* ---------------------------------------------------------------------- context */
#define NS(...) { alog("Context::%s -> NOT_SUPPORTED", __func__); return AMF_NOT_SUPPORTED; }
struct Context : AMFContext3 {
    AMF_REFCOUNT()
    AMF_PS_IMPL()
    AMF_RESULT OnSet(const wchar_t *n, const AMFVariantStruct &v) { alog("Context SetProperty %s = %s", W8(n).c_str(), vstr(&v).c_str()); return props_.set(n, v); }
    ID3D11Device *dev = nullptr; std::recursive_mutex dxmu;

    ~Context() { if (dev) dev->Release(); }
    AMF_RESULT AMF_STD_CALL QueryInterface(const AMFGuid &i, void **pp) override
    {
        if (!pp) return AMF_INVALID_POINTER;
        if (same_iid(i, AMFInterface::IID()) || same_iid(i, AMFPropertyStorage::IID()) || same_iid(i, AMFContext::IID()) ||
            same_iid(i, AMFContext1::IID()) || same_iid(i, AMFContext2::IID()) || same_iid(i, AMFContext3::IID())) { *pp = this; Acquire(); return AMF_OK; }
        alog("Context::QueryInterface unknown IID %08x", (unsigned)i.data1);
        *pp = NULL; return AMF_NO_INTERFACE;
    }
    AMF_RESULT AMF_STD_CALL Terminate() override
    {
        std::lock_guard<std::recursive_mutex> l(dxmu);
        if (dev) { dev->Release(); dev = nullptr; }
        return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL InitDX9(void *) override NS()
    void *AMF_STD_CALL GetDX9Device(AMF_DX_VERSION) override { return nullptr; }
    AMF_RESULT AMF_STD_CALL LockDX9() override NS()
    AMF_RESULT AMF_STD_CALL UnlockDX9() override NS()
    AMF_RESULT AMF_STD_CALL InitDX11(void *d, AMF_DX_VERSION v) override
    {
        alog("Context::InitDX11 device=%p version=%d", d, (int)v);
        /* bridge probe: without plh-bridge there is no encoder -> Parsec must fall back to something else */
        struct plh_conn *c = nullptr; struct plh_hello_reply hr;
        if (plh_conn_open(&c, PLH_CLIENT_ENCODER, "amfrt64-probe", &hr)) { alog("InitDX11: plh-bridge unreachable -> AMF_NO_DEVICE"); return AMF_NO_DEVICE; }
        plh_conn_close(c);
        if (d) {
            ID3D11Device *nd = (ID3D11Device *)d;
            std::lock_guard<std::recursive_mutex> l(dxmu);
            if (dev) dev->Release();
            dev = nd; dev->AddRef();
        }
        return AMF_OK;
    }
    void *AMF_STD_CALL GetDX11Device(AMF_DX_VERSION) override
    {
        std::lock_guard<std::recursive_mutex> l(dxmu);
        return dev;
    }
    AMF_RESULT AMF_STD_CALL LockDX11() override { dxmu.lock(); return AMF_OK; }
    AMF_RESULT AMF_STD_CALL UnlockDX11() override { dxmu.unlock(); return AMF_OK; }
    AMF_RESULT AMF_STD_CALL InitOpenCL(void *) override NS()
    void *AMF_STD_CALL GetOpenCLContext() override { return nullptr; }
    void *AMF_STD_CALL GetOpenCLCommandQueue() override { return nullptr; }
    void *AMF_STD_CALL GetOpenCLDeviceID() override { return nullptr; }
    AMF_RESULT AMF_STD_CALL GetOpenCLComputeFactory(AMFComputeFactory **) override NS()
    AMF_RESULT AMF_STD_CALL InitOpenCLEx(AMFComputeDevice *) override NS()
    AMF_RESULT AMF_STD_CALL LockOpenCL() override NS()
    AMF_RESULT AMF_STD_CALL UnlockOpenCL() override NS()
    AMF_RESULT AMF_STD_CALL InitOpenGL(amf_handle, amf_handle, amf_handle) override NS()
    amf_handle AMF_STD_CALL GetOpenGLContext() override { return nullptr; }
    amf_handle AMF_STD_CALL GetOpenGLDrawable() override { return nullptr; }
    AMF_RESULT AMF_STD_CALL LockOpenGL() override NS()
    AMF_RESULT AMF_STD_CALL UnlockOpenGL() override NS()
    AMF_RESULT AMF_STD_CALL InitXV(void *) override NS()
    void *AMF_STD_CALL GetXVDevice() override { return nullptr; }
    AMF_RESULT AMF_STD_CALL LockXV() override NS()
    AMF_RESULT AMF_STD_CALL UnlockXV() override NS()
    AMF_RESULT AMF_STD_CALL InitGralloc(void *) override NS()
    void *AMF_STD_CALL GetGrallocDevice() override { return nullptr; }
    AMF_RESULT AMF_STD_CALL LockGralloc() override NS()
    AMF_RESULT AMF_STD_CALL UnlockGralloc() override NS()

    AMF_RESULT AMF_STD_CALL AllocBuffer(AMF_MEMORY_TYPE t, amf_size n, AMFBuffer **pp) override
    {
        alog("AllocBuffer type=%d size=%zu", (int)t, (size_t)n);
        if (!pp) return AMF_INVALID_POINTER;
        BufferImpl *b = new BufferImpl; b->data.resize(n); *pp = b; return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL AllocSurface(AMF_MEMORY_TYPE t, AMF_SURFACE_FORMAT f, amf_int32 w, amf_int32 h, AMFSurface **pp) override
    {
        alog("AllocSurface type=%d fmt=%d %dx%d", (int)t, (int)f, w, h);
        if (!pp) return AMF_INVALID_POINTER;
        if (w <= 0 || h <= 0) return AMF_INVALID_ARG;
        if (!amf_fmt_supported(f)) return AMF_SURFACE_FORMAT_NOT_SUPPORTED;
        SurfaceImpl *s = new SurfaceImpl(t, f, w, h);
        if (t == AMF_MEMORY_HOST) {
            if (!s->build_planes()) { delete s; return AMF_INVALID_ARG; }
        } else if (t == AMF_MEMORY_DX11) {
            std::lock_guard<std::recursive_mutex> l(dxmu);
            if (!dev) { delete s; return AMF_NOT_INITIALIZED; }
            D3D11_TEXTURE2D_DESC d{}; d.Width = (UINT)w; d.Height = (UINT)h; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1;
            switch (f) {
            case AMF_SURFACE_NV12:        d.Format = DXGI_FORMAT_NV12; break;
            case AMF_SURFACE_P010:        d.Format = DXGI_FORMAT_P010; break;
            case AMF_SURFACE_BGRA:        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
            case AMF_SURFACE_R10G10B10A2: d.Format = DXGI_FORMAT_R10G10B10A2_UNORM; break;
            default:                      d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
            }
            d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            HRESULT hr = dev->CreateTexture2D(&d, NULL, &s->tex);
            if (FAILED(hr)) { alog("AllocSurface DX11: CreateTexture2D 0x%lx", (unsigned long)hr); delete s; return AMF_DIRECTX_FAILED; }
            s->planes.push_back(new PlaneImpl(AMF_PLANE_PACKED, s->tex, w, h, 0, amf_fmt_bpp(f), h));
        } else { delete s; return AMF_NOT_SUPPORTED; }
        *pp = s; return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL AllocAudioBuffer(AMF_MEMORY_TYPE, AMF_AUDIO_FORMAT, amf_int32, amf_int32, amf_int32, AMFAudioBuffer **) override NS()
    AMF_RESULT AMF_STD_CALL CreateBufferFromHostNative(void *p, amf_size n, AMFBuffer **pp, AMFBufferObserver *) override
    {
        if (!pp || !p) return AMF_INVALID_POINTER;
        BufferImpl *b = new BufferImpl; b->data.assign((uint8_t *)p, (uint8_t *)p + n); *pp = b; return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromHostNative(AMF_SURFACE_FORMAT f, amf_int32 w, amf_int32 h, amf_int32 hp, amf_int32 vp, void *data, AMFSurface **pp, AMFSurfaceObserver *) override
    {
        alog("CreateSurfaceFromHostNative fmt=%d %dx%d pitch=%d vpitch=%d", (int)f, w, h, hp, vp);
        if (!pp || !data) return AMF_INVALID_POINTER;
        if (!amf_fmt_supported(f)) return AMF_SURFACE_FORMAT_NOT_SUPPORTED;
        size_t sz = 0, uv_off = 0;
        if (!calc_host_surface_size(f, w, h, hp, vp, &sz, &uv_off)) return AMF_INVALID_ARG;
        int vh = vp ? vp : h;
        int bpp = amf_fmt_bpp(f);
        SurfaceImpl *s = new SurfaceImpl(AMF_MEMORY_HOST, f, w, h);
        s->pitch = hp;
        s->host.assign((uint8_t *)data, (uint8_t *)data + sz);
        if (amf_fmt_semiplanar(f)) {
            s->planes.push_back(new PlaneImpl(AMF_PLANE_Y, s->host.data(), w, h, hp, bpp, vh));
            s->planes.push_back(new PlaneImpl(AMF_PLANE_UV, s->host.data() + uv_off, (w + 1) / 2, (h + 1) / 2, hp, bpp * 2, (vh + 1) / 2));
        } else {
            s->planes.push_back(new PlaneImpl(AMF_PLANE_PACKED, s->host.data(), w, h, hp, 4, vh));
        }
        *pp = s; return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromDX9Native(void *, AMFSurface **, AMFSurfaceObserver *) override NS()
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromDX11Native(void *t, AMFSurface **pp, AMFSurfaceObserver *) override
    {
        if (!t || !pp) return AMF_INVALID_POINTER;
        ID3D11Texture2D *tx = (ID3D11Texture2D *)t; D3D11_TEXTURE2D_DESC d; tx->GetDesc(&d);
        AMF_SURFACE_FORMAT f = AMF_SURFACE_UNKNOWN;
        switch (d.Format) {
        case DXGI_FORMAT_NV12:
            f = AMF_SURFACE_NV12; break;
        case DXGI_FORMAT_P010:
            f = AMF_SURFACE_P010; break;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            f = AMF_SURFACE_BGRA; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            f = AMF_SURFACE_RGBA; break;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            f = AMF_SURFACE_R10G10B10A2; break;
        default: break;
        }
        alog("CreateSurfaceFromDX11Native %ux%u dxgi=%d -> amf fmt %d", d.Width, d.Height, (int)d.Format, (int)f);
        if (f == AMF_SURFACE_UNKNOWN) return AMF_SURFACE_FORMAT_NOT_SUPPORTED;
        if (d.Width == 0 || d.Height == 0 || d.Width > INT32_MAX || d.Height > INT32_MAX) return AMF_INVALID_ARG;
        SurfaceImpl *s = new SurfaceImpl(AMF_MEMORY_DX11, f, (int)d.Width, (int)d.Height);
        s->tex = tx; tx->AddRef();
        s->planes.push_back(new PlaneImpl(AMF_PLANE_PACKED, s->tex, (int)d.Width, (int)d.Height, 0,
                                          amf_fmt_bpp(f), (int)d.Height));
        *pp = s; return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromOpenGLNative(AMF_SURFACE_FORMAT, amf_handle, AMFSurface **, AMFSurfaceObserver *) override NS()
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromGrallocNative(amf_handle, AMFSurface **, AMFSurfaceObserver *) override NS()
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromOpenCLNative(AMF_SURFACE_FORMAT, amf_int32, amf_int32, void **, AMFSurface **, AMFSurfaceObserver *) override NS()
    AMF_RESULT AMF_STD_CALL CreateBufferFromOpenCLNative(void *, amf_size, AMFBuffer **) override NS()
    AMF_RESULT AMF_STD_CALL GetCompute(AMF_MEMORY_TYPE, AMFCompute **) override NS()
    /* AMFContext1 */
    AMF_RESULT AMF_STD_CALL CreateBufferFromDX11Native(void *, AMFBuffer **, AMFBufferObserver *) override NS()
    AMF_RESULT AMF_STD_CALL AllocBufferEx(AMF_MEMORY_TYPE t, amf_size n, AMF_BUFFER_USAGE, AMF_MEMORY_CPU_ACCESS, AMFBuffer **pp) override { return AllocBuffer(t, n, pp); }
    AMF_RESULT AMF_STD_CALL AllocSurfaceEx(AMF_MEMORY_TYPE t, AMF_SURFACE_FORMAT f, amf_int32 w, amf_int32 h, AMF_SURFACE_USAGE, AMF_MEMORY_CPU_ACCESS, AMFSurface **pp) override { return AllocSurface(t, f, w, h, pp); }
    AMF_RESULT AMF_STD_CALL InitVulkan(void *) override NS()
    void *AMF_STD_CALL GetVulkanDevice() override { return nullptr; }
    AMF_RESULT AMF_STD_CALL LockVulkan() override NS()
    AMF_RESULT AMF_STD_CALL UnlockVulkan() override NS()
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromVulkanNative(void *, AMFSurface **, AMFSurfaceObserver *) override NS()
    AMF_RESULT AMF_STD_CALL CreateBufferFromVulkanNative(void *, AMFBuffer **, AMFBufferObserver *) override NS()
    AMF_RESULT AMF_STD_CALL GetVulkanDeviceExtensions(amf_size *, const char **) override NS()
    /* AMFContext2 */
    AMF_RESULT AMF_STD_CALL InitDX12(void *, AMF_DX_VERSION) override NS()
    void *AMF_STD_CALL GetDX12Device(AMF_DX_VERSION) override { return nullptr; }
    AMF_RESULT AMF_STD_CALL LockDX12() override NS()
    AMF_RESULT AMF_STD_CALL UnlockDX12() override NS()
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromDX12Native(void *, AMFSurface **, AMFSurfaceObserver *) override NS()
    AMF_RESULT AMF_STD_CALL CreateBufferFromDX12Native(void *, AMFBuffer **, AMFBufferObserver *) override NS()
    /* AMFContext3 */
    AMF_RESULT AMF_STD_CALL CreateSharedResourceFromSurface(AMFSurface *, AMFSharedSurfaceResource *) override NS()
    AMF_RESULT AMF_STD_CALL CreateSurfaceFromSharedResource(AMF_MEMORY_TYPE, const AMFSharedSurfaceResource *, AMFSurface **) override NS()
};

/* ------------------------------------------------------------- Encoder: implementation */
Encoder::Encoder(Context *c, uint32_t codec_) : ctx(c), codec(codec_) { memset(&orp, 0, sizeof orp); memset(&shm, 0, sizeof shm); ctx->Acquire(); }
Encoder::~Encoder()
{
    close_session();
    for (auto b : out) b->Release();
    for (int i = 0; i < 2; i++) if (stage[i]) stage[i]->Release();
    ctx->Release();
}
AMFContext *Encoder::GetContext() { return ctx; }

AMF_RESULT Encoder::GetCaps(AMFCaps **pp)
{
    if (!pp) return AMF_INVALID_POINTER;
    std::lock_guard<std::recursive_mutex> l(mu);
    struct plh_conn *c = conn;
    struct plh_conn *tmp = nullptr;
    if (!c) {
        struct plh_hello_reply hr;
        if (plh_conn_open(&tmp, PLH_CLIENT_ENCODER, "amfrt64-caps", &hr)) {
            alog("GetCaps: plh-bridge unreachable");
            return AMF_NO_DEVICE;
        }
        c = tmp;
    }
    struct plh_enc_caps_reply cr = {};
    uint32_t len = 0;
    int st = plh_conn_request(c, PLH_MSG_ENC_CAPS, NULL, 0, &cr, sizeof cr, &len, 3000);
    if (tmp) plh_conn_close(tmp);
    if (st != PLH_OK || cr.status != 0 || len < sizeof cr) {
        alog("GetCaps: ENC_CAPS failed st=%d status=%d", st, cr.status);
        return AMF_NO_DEVICE;
    }
    *pp = new CapsImpl(codec, cr);
    uint32_t mw = codec == PLH_ENC_CODEC_HEVC ? cr.hevc_max_w :
                  codec == PLH_ENC_CODEC_AV1  ? cr.av1_max_w  : cr.h264_max_w;
    uint32_t mh = codec == PLH_ENC_CODEC_HEVC ? cr.hevc_max_h :
                  codec == PLH_ENC_CODEC_AV1  ? cr.av1_max_h  : cr.h264_max_h;
    alog("GetCaps(%s): backend=%s codecs=0x%x max=%ux%u", codec_tag(codec), cr.backend, cr.codecs, mw, mh);
    return AMF_OK;
}

void Encoder::close_session()
{
    if (conn) {
        if (open) { struct plh_enc_session_ref ref = {}; ref.session_id = sid; uint32_t l; plh_conn_request(conn, PLH_MSG_ENC_CLOSE, &ref, sizeof ref, NULL, 0, &l, 3000); }
        if (shm_ok) plh_shm_unmap(&shm);
        plh_conn_close(conn);
    }
    conn = nullptr; open = false; shm_ok = false;
}

static uint32_t rcmap(int64_t m, uint32_t codec)
{
    if (codec == PLH_ENC_CODEC_HEVC) {
        switch (m) {
        case AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CONSTANT_QP:
            return PLH_ENC_RC_CQP;
        case AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR:
        case AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_HIGH_QUALITY_CBR:
            return PLH_ENC_RC_CBR;
        case AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_LATENCY_CONSTRAINED_VBR:
        case AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR:
        case AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_QUALITY_VBR:
        case AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_HIGH_QUALITY_VBR:
            return PLH_ENC_RC_VBR;
        default:
            return PLH_ENC_RC_CBR;
        }
    }
    if (codec == PLH_ENC_CODEC_AV1) {
        switch (m) {
        case AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_CONSTANT_QP:
            return PLH_ENC_RC_CQP;
        case AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_CBR:
        case AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_HIGH_QUALITY_CBR:
            return PLH_ENC_RC_CBR;
        case AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_LATENCY_CONSTRAINED_VBR:
        case AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR:
        case AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_QUALITY_VBR:
        case AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_HIGH_QUALITY_VBR:
            return PLH_ENC_RC_VBR;
        default:
            return PLH_ENC_RC_CBR;
        }
    }
    switch (m) {
    case AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CONSTANT_QP:
        return PLH_ENC_RC_CQP;
    case AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR:
    case AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_HIGH_QUALITY_CBR:
        return PLH_ENC_RC_CBR;
    case AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR:
    case AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_LATENCY_CONSTRAINED_VBR:
    case AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_QUALITY_VBR:
    case AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_HIGH_QUALITY_VBR:
        return PLH_ENC_RC_VBR;
    default:
        return PLH_ENC_RC_CBR;
    }
}

static int32_t qmap(int64_t m, uint32_t codec)
{
    if (codec == PLH_ENC_CODEC_HEVC) {
        switch (m) {
        case AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED:        return 0;
        case AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_BALANCED:     return 1;
        case AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_QUALITY:
        case AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_HIGH_QUALITY: return 2;
        default: return -1;
        }
    }
    if (codec == PLH_ENC_CODEC_AV1) {
        switch (m) {
        case AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_SPEED:        return 0;
        case AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_BALANCED:     return 1;
        case AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_QUALITY:
        case AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_HIGH_QUALITY: return 2;
        default: return -1;
        }
    }
    switch (m) {
    case AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED:        return 0;
    case AMF_VIDEO_ENCODER_QUALITY_PRESET_BALANCED:     return 1;
    case AMF_VIDEO_ENCODER_QUALITY_PRESET_QUALITY:
    case AMF_VIDEO_ENCODER_QUALITY_PRESET_HIGH_QUALITY: return 2;
    default: return -1;
    }
}

static uint32_t profmap(int64_t m, uint32_t codec)
{
    if (codec == PLH_ENC_CODEC_HEVC) {
        if (m == AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10) return 2u;
        return m == AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN ? 1u : 0u;
    }
    if (codec == PLH_ENC_CODEC_AV1) {
        return 0u;
    }
    switch (m) {
    case AMF_VIDEO_ENCODER_PROFILE_BASELINE:
    case AMF_VIDEO_ENCODER_PROFILE_CONSTRAINED_BASELINE:
        return 66u;
    case AMF_VIDEO_ENCODER_PROFILE_MAIN:
        return 77u;
    case AMF_VIDEO_ENCODER_PROFILE_HIGH:
    case AMF_VIDEO_ENCODER_PROFILE_CONSTRAINED_HIGH:
        return 100u;
    default:
        return 0u;
    }
}

static uint32_t av1_qindex_to_qp(int64_t qi)
{
    if (qi <= 0) return 0;
    int64_t q = (qi + 2) / 5;
    if (q > 51) q = 51;
    return (uint32_t)q;
}

void Encoder::apply_live(const wchar_t *n, const AMFVariantStruct &v)
{
    std::wstring s = n;
    if (s.rfind(L"Hevc", 0) == 0) s = s.substr(4);
    else if (s.rfind(L"Av1", 0) == 0) s = s.substr(3);
    if ((s == L"TargetBitrate" || s == L"PeakBitrate") && v.type == AMF_VARIANT_INT64) {
        std::lock_guard<std::recursive_mutex> l(mu);
        if (!open || !conn) return;
        int64_t t = 0, p = 0; geti(L"TargetBitrate", &t); geti(L"PeakBitrate", &p);
        struct plh_enc_reconfig rc = {};
        rc.session_id = sid;
        rc.bitrate = t > 0 ? (t > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)t) : 0u;
        rc.peak_bitrate = p > 0 ? (p > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)p) : 0u;
        uint32_t len = 0;
        int r = plh_conn_request(conn, PLH_MSG_ENC_RECONFIG, &rc, sizeof rc, NULL, 0, &len, 3000);
        alog("bitrate reconfig %lld/%lld -> %d", (long long)t, (long long)p, r);
    } else if (s == L"FrameRate" && v.type == AMF_VARIANT_RATE) {
        std::lock_guard<std::recursive_mutex> l(mu);
        if (!open || !conn) return;
        if (v.rateValue.num < 1 || v.rateValue.num > 65535 || v.rateValue.den < 1 || v.rateValue.den > 65535) return;
        struct plh_enc_reconfig_ex rc = {};
        rc.session_id = sid;
        rc.flags = PLH_ENC_RECFG_FPS;
        rc.fps_num = v.rateValue.num;
        rc.fps_den = v.rateValue.den;
        uint32_t len = 0;
        int r = plh_conn_request(conn, PLH_MSG_ENC_RECONFIG_EX, &rc, sizeof rc, NULL, 0, &len, 3000);
        alog("fps reconfig %u/%u -> %d", rc.fps_num, rc.fps_den, r);
    } else if ((s == L"QPI" || s == L"QPP" || s == L"QP_I" || s == L"QP_P" ||
                s == L"QIndex_Intra" || s == L"QIndex_Inter") && v.type == AMF_VARIANT_INT64) {
        std::lock_guard<std::recursive_mutex> l(mu);
        if (!open || !conn) return;
        bool is_av1_q = (s == L"QIndex_Intra" || s == L"QIndex_Inter");
        if (!is_av1_q && (v.int64Value < 0 || v.int64Value > 51)) return;
        if (is_av1_q && (v.int64Value < 1 || v.int64Value > 255)) return;
        struct plh_enc_reconfig_ex rc = {};
        rc.session_id = sid;
        rc.flags = PLH_ENC_RECFG_QP;
        uint32_t qv = is_av1_q ? av1_qindex_to_qp(v.int64Value) : (uint32_t)v.int64Value;
        if (s == L"QPI" || s == L"QP_I" || s == L"QIndex_Intra") rc.qp_i = qv;
        else rc.qp_p = qv;
        uint32_t len = 0;
        int r = plh_conn_request(conn, PLH_MSG_ENC_RECONFIG_EX, &rc, sizeof rc, NULL, 0, &len, 3000);
        alog("qp reconfig %s=%lld -> %d", W8(n).c_str(), (long long)v.int64Value, r);
    }
}

AMF_RESULT Encoder::Init(AMF_SURFACE_FORMAT format, amf_int32 width, amf_int32 height)
{
    std::lock_guard<std::recursive_mutex> l(mu);
    alog("%s Init fmt=%d %dx%d", codec_tag(codec), (int)format, width, height);
    if (open) return AMF_ALREADY_INITIALIZED;
    uint32_t pf = 0;
    switch (format) {
    case AMF_SURFACE_NV12:        pf = PLH_FMT_NV12; break;
    case AMF_SURFACE_BGRA:        pf = PLH_FMT_BGRA8; break;
    case AMF_SURFACE_RGBA:        pf = PLH_FMT_RGBA8; break;
    case AMF_SURFACE_P010:        pf = PLH_FMT_P010; break;
    case AMF_SURFACE_R10G10B10A2: pf = PLH_FMT_RGBA10; break;
    default: break;
    }
    if (!pf) return AMF_SURFACE_FORMAT_NOT_SUPPORTED;
    struct plh_hello_reply hr;
    if (plh_conn_open(&conn, PLH_CLIENT_ENCODER, "amfrt64", &hr)) { conn = nullptr; alog("Init: plh-bridge unreachable"); return AMF_NO_DEVICE; }

    struct plh_enc_open o; memset(&o, 0, sizeof o);
    int64_t v = 0;
    AMFVariantStruct vs; AMFVariantInit(&vs);
    o.codec = codec;
    if (codec == PLH_ENC_CODEC_HEVC) {
        if (props_.geti(AMF_VIDEO_ENCODER_HEVC_PROFILE, &v)) o.profile = profmap(v, codec);
    } else if (codec == PLH_ENC_CODEC_AV1) {
        if (props_.geti(AMF_VIDEO_ENCODER_AV1_PROFILE, &v)) o.profile = profmap(v, codec);
    } else {
        if (props_.geti(AMF_VIDEO_ENCODER_PROFILE, &v)) o.profile = profmap(v, codec);
    }
    o.width = width > 0 ? (uint32_t)width : 0u;
    o.height = height > 0 ? (uint32_t)height : 0u;
    o.fps_num = 60; o.fps_den = 1;
    if (getv(L"FrameRate", &vs)) {
        if (vs.type == AMF_VARIANT_RATE && vs.rateValue.num && vs.rateValue.den) {
            o.fps_num = vs.rateValue.num; o.fps_den = vs.rateValue.den;
        }
        AMFVariantClear(&vs);
    }
    /* Init()/ReInit() arguments win (AMF semantics: they update FrameSize); the property only fills in a missing size.
     * A stale FrameSize from the previous session must never override a new size (virtual display / display switch). */
    if ((width <= 0 || height <= 0) && getv(L"FrameSize", &vs)) {
        if (vs.type == AMF_VARIANT_SIZE && vs.sizeValue.width > 0 && vs.sizeValue.height > 0) {
            o.width = (uint32_t)vs.sizeValue.width; o.height = (uint32_t)vs.sizeValue.height;
        }
        AMFVariantClear(&vs);
    }
    if (o.width == 0 || o.height == 0) { close_session(); return AMF_INVALID_ARG; }
    o.rc = geti(L"RateControlMethod", &v) ? rcmap(v, codec) : (uint32_t)PLH_ENC_RC_CBR;
    o.bitrate = geti(L"TargetBitrate", &v) && v > 0 ? (uint32_t)v : 10000000u;
    o.peak_bitrate = geti(L"PeakBitrate", &v) && v > 0 ? (uint32_t)v : o.bitrate;
    o.vbv_size = geti(L"VBVBufferSize", &v) && v > 0 ? (uint32_t)v : 0u;
    if (codec == PLH_ENC_CODEC_HEVC) {
        if (props_.geti(AMF_VIDEO_ENCODER_HEVC_QP_I, &v)) o.qp_i = (uint32_t)v;
        if (props_.geti(AMF_VIDEO_ENCODER_HEVC_QP_P, &v)) o.qp_p = (uint32_t)v;
        if (props_.geti(AMF_VIDEO_ENCODER_HEVC_MIN_QP_I, &v) || props_.geti(AMF_VIDEO_ENCODER_HEVC_MIN_QP_P, &v))
            o.min_qp = (uint32_t)v;
        if (props_.geti(AMF_VIDEO_ENCODER_HEVC_MAX_QP_I, &v) || props_.geti(AMF_VIDEO_ENCODER_HEVC_MAX_QP_P, &v))
            o.max_qp = (uint32_t)v;
    } else if (codec == PLH_ENC_CODEC_AV1) {
        if (props_.geti(AMF_VIDEO_ENCODER_AV1_Q_INDEX_INTRA, &v)) o.qp_i = av1_qindex_to_qp(v);
        if (props_.geti(AMF_VIDEO_ENCODER_AV1_Q_INDEX_INTER, &v)) o.qp_p = av1_qindex_to_qp(v);
        if (props_.geti(AMF_VIDEO_ENCODER_AV1_MIN_Q_INDEX_INTRA, &v) || props_.geti(AMF_VIDEO_ENCODER_AV1_MIN_Q_INDEX_INTER, &v))
            o.min_qp = av1_qindex_to_qp(v);
        if (props_.geti(AMF_VIDEO_ENCODER_AV1_MAX_Q_INDEX_INTRA, &v) || props_.geti(AMF_VIDEO_ENCODER_AV1_MAX_Q_INDEX_INTER, &v))
            o.max_qp = av1_qindex_to_qp(v);
    } else {
        if (props_.geti(AMF_VIDEO_ENCODER_QP_I, &v)) o.qp_i = (uint32_t)v;
        if (props_.geti(AMF_VIDEO_ENCODER_QP_P, &v)) o.qp_p = (uint32_t)v;
        if (props_.geti(AMF_VIDEO_ENCODER_MIN_QP, &v)) o.min_qp = (uint32_t)v;
        if (props_.geti(AMF_VIDEO_ENCODER_MAX_QP, &v)) o.max_qp = (uint32_t)v;
    }
    o.idr_period = 0;
    if (codec == PLH_ENC_CODEC_H264 && props_.geti(AMF_VIDEO_ENCODER_IDR_PERIOD, &v)) {
        o.idr_period = v > 0 ? (v > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)v) : 0u;
    }
    if (codec == PLH_ENC_CODEC_HEVC && props_.geti(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, &v)) {
        int64_t g = 1;
        props_.geti(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, &g);
        if (g <= 0 || v <= 0) {
            o.idr_period = 0;
        } else {
            uint64_t uv = (uint64_t)v, ug = (uint64_t)g;
            o.idr_period = (uv > UINT32_MAX / ug) ? UINT32_MAX : (uint32_t)(uv * ug);
        }
    }
    if (codec == PLH_ENC_CODEC_AV1 && props_.geti(AMF_VIDEO_ENCODER_AV1_GOP_SIZE, &v)) {
        o.idr_period = v > 0 ? (v > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)v) : 0u;
    }
    o.quality = -1;
    if (geti(L"QualityPreset", &v)) o.quality = qmap(v, codec);
    if (codec == PLH_ENC_CODEC_HEVC) {
        if (props_.geti(AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE, &v)) o.full_range = (v != 0) ? 1u : 0u;
    } else if (codec == PLH_ENC_CODEC_AV1) {
        if (props_.geti(AMF_VIDEO_ENCODER_AV1_NOMINAL_RANGE, &v)) o.full_range = (v != 0) ? 1u : 0u;
    } else {
        if (props_.geti(AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR, &v)) o.full_range = (v != 0) ? 1u : 0u;
    }

    /* HDR10 / 10-bit detection */
    bool want_hdr10 = (pf == PLH_FMT_P010 || pf == PLH_FMT_RGBA10);
    if (codec == PLH_ENC_CODEC_HEVC) {
        if (o.profile == 2u) want_hdr10 = true;
        if (props_.geti(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH, &v) && v == AMF_COLOR_BIT_DEPTH_10)
            want_hdr10 = true;
        if (props_.geti(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC, &v) &&
            v == AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084)
            want_hdr10 = true;
        if (want_hdr10 && o.profile == 0u) o.profile = 2u;
    } else if (codec == PLH_ENC_CODEC_AV1) {
        if (props_.geti(AMF_VIDEO_ENCODER_AV1_COLOR_BIT_DEPTH, &v) && v == AMF_COLOR_BIT_DEPTH_10)
            want_hdr10 = true;
        if (props_.geti(AMF_VIDEO_ENCODER_AV1_OUTPUT_TRANSFER_CHARACTERISTIC, &v) &&
            v == AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084)
            want_hdr10 = true;
    }
    if (want_hdr10) o.flags |= PLH_ENC_OPEN_F_HDR10;

    o.in_format = pf; o.in_slot_count = 2;
    alog("ENC_OPEN codec=%u prof=%u %ux%u %u/%u rc=%u br=%u peak=%u idr=%u q=%d fr=%u fmt=%u flags=0x%x",
         o.codec, o.profile, o.width, o.height, o.fps_num, o.fps_den, o.rc, o.bitrate,
         o.peak_bitrate, o.idr_period, (int)o.quality, o.full_range, o.in_format, o.flags);

    uint32_t len = 0;
    int st = plh_conn_request(conn, PLH_MSG_ENC_OPEN, &o, sizeof o, &orp, sizeof orp, &len, 8000);
    if (st || orp.status != 0 || len < sizeof orp) { alog("ENC_OPEN failed st=%d status=%d", st, orp.status); close_session(); return AMF_CODEC_NOT_SUPPORTED; }
    if (plh_shm_map(&shm, orp.shm_name, orp.shm_size)) { alog("shm_map failed %s", orp.shm_name); sid = orp.session_id; open = true; close_session(); return AMF_FAIL; }
    shm_ok = true; sid = orp.session_id; open = true;

    bool bounds_ok = orp.in_slot_count > 0 && orp.in_slot_size > 0 && orp.out_size > 0 &&
                     orp.in_offset <= shm.size &&
                     (uint64_t)orp.in_slot_count <= (shm.size - orp.in_offset) / orp.in_slot_size &&
                     orp.out_offset <= shm.size &&
                     orp.out_size <= shm.size - orp.out_offset;
    if (!bounds_ok) {
        alog("ENC_OPEN invalid shm bounds (size=%zu in=%llu+%u*%llu out=%llu+%llu)",
             shm.size, (unsigned long long)orp.in_offset, orp.in_slot_count,
             (unsigned long long)orp.in_slot_size, (unsigned long long)orp.out_offset,
             (unsigned long long)orp.out_size);
        close_session();
        return AMF_FAIL;
    }

    w = (int)o.width; h = (int)o.height; fmt = format; drained = false;
    for (auto b : out) b->Release();
    out.clear(); nframes = 0;   /* new session: first frame is an IDR, slots restart at 0 */

    /* Populate EXTRADATA property (SPS+PPS, VPS+SPS+PPS, or AV1 Sequence OBU) */
    {
        struct plh_enc_session_ref ref = {};
        ref.session_id = sid;
        uint8_t ed[1024];
        uint32_t edlen = 0;
        if (plh_conn_request(conn, PLH_MSG_ENC_EXTRADATA, &ref, sizeof ref, ed, sizeof ed, &edlen, 3000) == PLH_OK &&
            edlen > 0 && edlen <= sizeof ed) {
            BufferImpl *eb = new BufferImpl;
            eb->data.assign(ed, ed + edlen);
            AMFVariantStruct ev; AMFVariantInit(&ev);
            ev.type = AMF_VARIANT_INTERFACE;
            ev.pInterface = eb;
            const wchar_t *edk = codec == PLH_ENC_CODEC_HEVC ? AMF_VIDEO_ENCODER_HEVC_EXTRADATA :
                                 codec == PLH_ENC_CODEC_AV1  ? AMF_VIDEO_ENCODER_AV1_EXTRA_DATA :
                                                               AMF_VIDEO_ENCODER_EXTRADATA;
            props_.set(edk, ev);
            eb->Release();
            alog("session %u extradata: %u bytes", sid, edlen);
        }
    }

    alog("session %u opened (backend %s)", sid, orp.backend);
    return AMF_OK;
}

AMF_RESULT Encoder::ReInit(amf_int32 width, amf_int32 height)
{
    std::lock_guard<std::recursive_mutex> l(mu);
    alog("ReInit %dx%d", width, height);
    AMF_SURFACE_FORMAT f = fmt;
    close_session();
    for (auto b : out) b->Release();
    out.clear(); nframes = 0; drained = false;
    AMFVariantStruct z; AMFVariantInit(&z);
    z.type = AMF_VARIANT_SIZE; z.sizeValue.width = width; z.sizeValue.height = height;
    const wchar_t *fsk = codec == PLH_ENC_CODEC_HEVC ? L"HevcFrameSize" :
                         codec == PLH_ENC_CODEC_AV1  ? L"Av1FrameSize"  : L"FrameSize";
    props_.set(fsk, z);
    return Init(f, width, height);
}

AMF_RESULT Encoder::Terminate()
{
    alog("Terminate");
    std::lock_guard<std::recursive_mutex> l(mu);
    close_session();
    for (auto b : out) b->Release();
    out.clear();
    for (int i = 0; i < 2; i++) {
        if (stage[i]) { stage[i]->Release(); stage[i] = nullptr; }
        stage_dev[i] = nullptr;
        memset(&stage_desc[i], 0, sizeof stage_desc[i]);
    }
    stage_idx = 0;
    drained = false;
    return AMF_OK;
}

/* The frame sent to the bridge must be exactly the session size. When the source is smaller (texture/surface
 * not yet resized after a display switch) the missing area is filled with black instead of failing the frame. */
static void pad_black(uint8_t *slot, uint32_t stride, uint64_t uvoff, uint32_t pixfmt, uint32_t cw, uint32_t ch, uint32_t w, uint32_t h)
{
    if (cw >= w && ch >= h) return;
    if (pixfmt == PLH_FMT_NV12) {
        uint32_t uvw = (w + 1u) & ~1u;
        uint32_t uvcw = cw < uvw ? cw : uvw;
        for (uint32_t y = 0; y < h; y++) if (y >= ch) memset(slot + (size_t)y * stride, 16, w); else if (cw < w) memset(slot + (size_t)y * stride + cw, 16, w - cw);
        for (uint32_t y = 0; y < (h + 1) / 2; y++) {
            uint8_t *row = slot + uvoff + (size_t)y * stride;
            if (y >= (ch + 1) / 2) memset(row, 128, uvw); else if (uvcw < uvw) memset(row + uvcw, 128, uvw - uvcw);
        }
    } else if (pixfmt == PLH_FMT_P010) {
        uint32_t uvw = (w + 1u) & ~1u;
        uint32_t uvcw = cw < uvw ? cw : uvw;
        for (uint32_t y = 0; y < h; y++) {
            uint16_t *row = (uint16_t *)(slot + (size_t)y * stride);
            uint32_t from = y >= ch ? 0 : cw;
            for (uint32_t x = from; x < w; x++) row[x] = 0x0400u; /* Y=16<<6 */
        }
        for (uint32_t y = 0; y < (h + 1) / 2; y++) {
            uint16_t *row = (uint16_t *)(slot + uvoff + (size_t)y * stride);
            uint32_t from = y >= (ch + 1) / 2 ? 0 : uvcw;
            for (uint32_t x = from; x < uvw; x++) row[x] = 0x8000u; /* UV=128<<6 */
        }
    } else {
        uint32_t blk = (pixfmt == PLH_FMT_RGBA10 || pixfmt == PLH_FMT_BGRA10) ? 0xc0000000u : 0xff000000u;
        for (uint32_t y = 0; y < h; y++) {
            uint32_t *row = (uint32_t *)(slot + (size_t)y * stride);
            uint32_t from = y >= ch ? 0 : cw;
            for (uint32_t x = from; x < w; x++) row[x] = blk;
        }
    }
}

struct DX11LockGuard {
    Context *c;
    explicit DX11LockGuard(Context *ctx_) : c(ctx_) { c->LockDX11(); }
    ~DX11LockGuard() { c->UnlockDX11(); }
};

AMF_RESULT Encoder::read_texture(SurfaceImpl *s, uint8_t *slot, uint32_t stride, uint64_t *uvoff, uint32_t *pf, uint32_t *rw, uint32_t *rh)
{
    ID3D11Texture2D *src = s->tex; D3D11_TEXTURE2D_DESC d; src->GetDesc(&d);
    uint32_t pixfmt = 0;
    switch (d.Format) {
    case DXGI_FORMAT_NV12:
        pixfmt = PLH_FMT_NV12; break;
    case DXGI_FORMAT_P010:
        pixfmt = PLH_FMT_P010; break;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        pixfmt = PLH_FMT_BGRA8; break;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        pixfmt = PLH_FMT_BGRX8; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        pixfmt = PLH_FMT_RGBA8; break;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        pixfmt = PLH_FMT_RGBA10; break;
    default:
        return AMF_SURFACE_FORMAT_NOT_SUPPORTED;
    }

    ID3D11Device *dev = nullptr; src->GetDevice(&dev); if (!dev) return AMF_DIRECTX_FAILED;
    ID3D11DeviceContext *dc = nullptr; dev->GetImmediateContext(&dc);
    if (!dc) { dev->Release(); return AMF_DIRECTX_FAILED; }

    AMF_RESULT r = AMF_OK;
    {
        DX11LockGuard dxlock(ctx);
        int idx = stage_idx;
        stage_idx ^= 1;
        if (!stage[idx] || stage_dev[idx] != dev || stage_desc[idx].Width != d.Width ||
            stage_desc[idx].Height != d.Height || stage_desc[idx].Format != d.Format) {
            if (stage[idx]) { stage[idx]->Release(); stage[idx] = nullptr; stage_dev[idx] = nullptr; }
            D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.MiscFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            sd.MipLevels = 1; sd.ArraySize = 1; sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
            HRESULT hr = dev->CreateTexture2D(&sd, NULL, &stage[idx]);
            if (FAILED(hr)) { alog("staging[%d] CreateTexture2D 0x%lx", idx, (unsigned long)hr); dc->Release(); dev->Release(); return AMF_DIRECTX_FAILED; }
            stage_desc[idx] = sd;
            stage_dev[idx] = dev;
        }
        dc->CopySubresourceRegion(stage[idx], 0, 0, 0, 0, src, 0, NULL);
        D3D11_MAPPED_SUBRESOURCE m;
        HRESULT hr = dc->Map(stage[idx], 0, D3D11_MAP_READ, 0, &m);
        if (FAILED(hr)) { alog("Map 0x%lx", (unsigned long)hr); r = AMF_DIRECTX_FAILED; }
        else {
            uint32_t cw = d.Width < (uint32_t)w ? d.Width : (uint32_t)w, ch = d.Height < (uint32_t)h ? d.Height : (uint32_t)h;
            const uint8_t *p = (const uint8_t *)m.pData;
            if (pixfmt == PLH_FMT_NV12 || pixfmt == PLH_FMT_P010) {
                uint32_t bpp = pixfmt == PLH_FMT_P010 ? 2u : 1u;
                for (uint32_t y = 0; y < ch; y++) memcpy(slot + (size_t)y * stride, p + (size_t)y * m.RowPitch, (size_t)cw * bpp);
                *uvoff = (uint64_t)stride * (uint32_t)h;
                const uint8_t *uv = p + (size_t)m.RowPitch * d.Height;
                uint32_t uv_cw = ((cw + 1u) & ~1u) * bpp;
                if (uv_cw > m.RowPitch) uv_cw = m.RowPitch;
                for (uint32_t y = 0; y < (ch + 1) / 2; y++) memcpy(slot + *uvoff + (size_t)y * stride, uv + (size_t)y * m.RowPitch, uv_cw);
            } else {
                for (uint32_t y = 0; y < ch; y++) memcpy(slot + (size_t)y * stride, p + (size_t)y * m.RowPitch, (size_t)cw * 4);
                *uvoff = 0;
            }
            *pf = pixfmt;
            dc->Unmap(stage[idx], 0);
            pad_black(slot, stride, *uvoff, pixfmt, cw, ch, (uint32_t)w, (uint32_t)h);
            *rw = (uint32_t)w; *rh = (uint32_t)h;
        }
    }
    dc->Release(); dev->Release();
    return r;
}

AMF_RESULT Encoder::SubmitInput(AMFData *data)
{
    std::lock_guard<std::recursive_mutex> l(mu);
    if (!data) { alog("SubmitInput(NULL) = end of stream"); drained = true; return AMF_OK; }
    if (!open) return AMF_NOT_INITIALIZED;
    AMFSurface *sf = nullptr;
    if (data->QueryInterface(AMFSurface::IID(), (void **)&sf) != AMF_OK) { alog("SubmitInput: not a surface"); return AMF_INVALID_DATA_TYPE; }
    SurfaceImpl *s = static_cast<SurfaceImpl *>(sf);   /* our surfaces only */

    /* forced IDR: property of the surface or of the component */
    int64_t ft = 0; bool force = false;
    const wchar_t *fk = codec == PLH_ENC_CODEC_HEVC ? AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE :
                        codec == PLH_ENC_CODEC_AV1  ? AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE :
                                                      AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE;
    auto is_forced_key = [this](int64_t t) {
        if (codec == PLH_ENC_CODEC_HEVC)
            return t == AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR || t == AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_I;
        if (codec == PLH_ENC_CODEC_AV1)
            return t == AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_KEY || t == AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_INTRA_ONLY;
        return t == AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR || t == AMF_VIDEO_ENCODER_PICTURE_TYPE_I;
    };
    if (s->props_.geti(fk, &ft) && is_forced_key(ft)) force = true;
    if (codec == PLH_ENC_CODEC_HEVC) {
        if (s->props_.geti(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, &ft) && ft != 0) force = true;
    } else if (codec == PLH_ENC_CODEC_AV1) {
        if (s->props_.geti(AMF_VIDEO_ENCODER_AV1_FORCE_INSERT_SEQUENCE_HEADER, &ft) && ft != 0) force = true;
    } else {
        if ((s->props_.geti(AMF_VIDEO_ENCODER_INSERT_SPS, &ft) && ft != 0) ||
            (s->props_.geti(AMF_VIDEO_ENCODER_INSERT_PPS, &ft) && ft != 0))
            force = true;
    }
    if (props_.geti(fk, &ft)) {
        if (is_forced_key(ft)) force = true;
        AMFVariantStruct z; AMFVariantInit(&z); z.type = AMF_VARIANT_INT64;
        props_.set(fk, z);
    }
    uint32_t enc_flags = (force || nframes == 0) ? PLH_ENC_FRAME_F_FORCE_IDR : 0u;
    amf_pts dur = s->GetDuration();
    uint8_t *shmb = (uint8_t *)shm.ptr;

    struct plh_enc_frame_reply rr = {};
    uint32_t len = 0;
    bool encoded = false;

    /* Zero-copy / direct capture handoff path for tagged DXGI capture textures */
    if (s->mem == AMF_MEMORY_DX11 && s->tex && direct_capture_enabled()) {
        struct plh_cap_frame_tag tag = {};
        UINT ts = sizeof(tag);
        if (SUCCEEDED(s->tex->GetPrivateData(PLH_CAP_FRAME_TAG_GUID, &ts, &tag)) &&
            ts == sizeof(tag) && tag.frame_id != 0 &&
            tag.width == (uint32_t)w && tag.height == (uint32_t)h) {
            struct plh_enc_frame cfr = {};
            cfr.session_id = sid;
            cfr.source = PLH_ENC_SRC_CAPTURE;
            cfr.flags = enc_flags;
            cfr.width = tag.width;
            cfr.height = tag.height;
            cfr.format = tag.format;
            cfr.capture_frame_id = tag.frame_id;
            cfr.pts = (uint64_t)s->GetPts();
            int cst = plh_conn_request(conn, PLH_MSG_ENC_FRAME, &cfr, sizeof cfr, &rr, sizeof rr, &len, 5000);
            if (cst == PLH_OK && rr.status == 0 && len >= sizeof rr) {
                encoded = true;
            } else {
                alog("ENC_FRAME direct capture id=%llu failed (st=%d status=%d), falling back to readback",
                     (unsigned long long)tag.frame_id, cst, rr.status);
            }
        }
    }

    if (!encoded) {
        bool is_nv12 = (s->fmt == AMF_SURFACE_NV12);
        bool is_p010 = (s->fmt == AMF_SURFACE_P010);
        if (s->mem == AMF_MEMORY_DX11 && s->tex) {
            D3D11_TEXTURE2D_DESC td; s->tex->GetDesc(&td);
            is_nv12 = (td.Format == DXGI_FORMAT_NV12);
            is_p010 = (td.Format == DXGI_FORMAT_P010);
        }
        uint32_t sw = (uint32_t)w, sh = (uint32_t)h;
        uint32_t bpp = is_nv12 ? 1u : is_p010 ? 2u : 4u;
        uint32_t stride = (sw * bpp + 255u) & ~255u;
        uint64_t need = (is_nv12 || is_p010)
            ? (uint64_t)stride * ((uint64_t)sh + ((uint64_t)sh + 1u) / 2u)
            : (uint64_t)stride * (uint64_t)sh;
        if (need > orp.in_slot_size) {
            alog("SubmitInput: frame needs %llu bytes > slot size %llu",
                 (unsigned long long)need, (unsigned long long)orp.in_slot_size);
            sf->Release();
            return AMF_OUT_OF_RANGE;
        }

        uint32_t slotno = (uint32_t)(nframes % orp.in_slot_count);
        uint8_t *slot = shmb + orp.in_offset + (uint64_t)slotno * orp.in_slot_size;
        struct plh_enc_frame fr; memset(&fr, 0, sizeof fr);
        fr.session_id = sid; fr.source = PLH_ENC_SRC_SLOT; fr.slot = slotno; fr.flags = enc_flags;
        fr.stride = stride; fr.pts = (uint64_t)s->GetPts();
        AMF_RESULT r = AMF_OK;
        if (s->mem == AMF_MEMORY_DX11 && s->tex) {
            r = read_texture(s, slot, stride, &fr.uv_offset, &fr.format, &fr.width, &fr.height);
        } else if (s->mem == AMF_MEMORY_HOST && !s->planes.empty()) {
            uint32_t cw = (uint32_t)(s->w < w ? s->w : w), ch = (uint32_t)(s->h < h ? s->h : h);
            fr.width = sw; fr.height = sh;
            if (amf_fmt_semiplanar(s->fmt)) {
                if (s->planes.size() < 2 || !s->planes[0]->ptr || !s->planes[1]->ptr) {
                    r = AMF_INVALID_ARG;
                } else {
                    uint32_t sbpp = (s->fmt == AMF_SURFACE_P010) ? 2u : 1u;
                    fr.format = (s->fmt == AMF_SURFACE_P010) ? PLH_FMT_P010 : PLH_FMT_NV12;
                    fr.uv_offset = (uint64_t)stride * sh;
                    for (uint32_t y = 0; y < ch; y++) memcpy(slot + (size_t)y * stride, (uint8_t *)s->planes[0]->ptr + (size_t)y * s->planes[0]->pitch, (size_t)cw * sbpp);
                    uint32_t uv_cw = ((cw + 1u) & ~1u) * sbpp;
                    if (uv_cw > (uint32_t)s->planes[1]->pitch) uv_cw = (uint32_t)s->planes[1]->pitch;
                    for (uint32_t y = 0; y < (ch + 1) / 2; y++) memcpy(slot + fr.uv_offset + (size_t)y * stride, (uint8_t *)s->planes[1]->ptr + (size_t)y * s->planes[1]->pitch, uv_cw);
                    pad_black(slot, stride, fr.uv_offset, fr.format, cw, ch, sw, sh);
                }
            } else {
                if (!s->planes[0]->ptr) {
                    r = AMF_INVALID_ARG;
                } else {
                    fr.format = s->fmt == AMF_SURFACE_BGRA ? PLH_FMT_BGRA8 :
                                s->fmt == AMF_SURFACE_R10G10B10A2 ? PLH_FMT_RGBA10 : PLH_FMT_RGBA8;
                    for (uint32_t y = 0; y < ch; y++) memcpy(slot + (size_t)y * stride, (uint8_t *)s->planes[0]->ptr + (size_t)y * s->planes[0]->pitch, (size_t)cw * 4);
                    pad_black(slot, stride, fr.uv_offset, fr.format, cw, ch, sw, sh);
                }
            }
        } else r = AMF_NOT_SUPPORTED;
        if (r != AMF_OK) { alog("SubmitInput: surface read failed %d (mem=%d)", (int)r, (int)s->mem); sf->Release(); return r; }

        int st = plh_conn_request(conn, PLH_MSG_ENC_FRAME, &fr, sizeof fr, &rr, sizeof rr, &len, 5000);
        if (st || rr.status != 0 || len < sizeof rr) { sf->Release(); alog("ENC_FRAME failed st=%d status=%d", st, rr.status); return AMF_FAIL; }
    }
    sf->Release();
    if (rr.size > orp.out_size) {
        alog("ENC_FRAME reply size %llu > out_size %llu", (unsigned long long)rr.size, (unsigned long long)orp.out_size);
        return AMF_FAIL;
    }
    BufferImpl *b = new BufferImpl;
    b->data.assign(shmb + orp.out_offset, shmb + orp.out_offset + rr.size);
    b->pts = (amf_pts)rr.pts;
    b->dur = dur;
    AMFVariantStruct t; AMFVariantInit(&t); t.type = AMF_VARIANT_INT64;
    if (codec == PLH_ENC_CODEC_HEVC) {
        t.int64Value = rr.keyframe ? (amf_int64)AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR
                                   : (amf_int64)AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_P;
        b->props_.set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE, t);
    } else if (codec == PLH_ENC_CODEC_AV1) {
        t.int64Value = rr.keyframe ? (amf_int64)AMF_VIDEO_ENCODER_AV1_OUTPUT_FRAME_TYPE_KEY
                                   : (amf_int64)AMF_VIDEO_ENCODER_AV1_OUTPUT_FRAME_TYPE_INTER;
        b->props_.set(AMF_VIDEO_ENCODER_AV1_OUTPUT_FRAME_TYPE, t);
    } else {
        t.int64Value = rr.keyframe ? (amf_int64)AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR
                                   : (amf_int64)AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_P;
        b->props_.set(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, t);
    }
    out.push_back(b);
    nframes++;
    if (nframes <= 3 || nframes % 600 == 0) alog("frame %llu: %llu bytes key=%u encode=%lluus", (unsigned long long)nframes, (unsigned long long)rr.size, rr.keyframe, (unsigned long long)(rr.encode_ns / 1000));
    return AMF_OK;
}

AMF_RESULT Encoder::QueryOutput(AMFData **pp)
{
    if (!pp) return AMF_INVALID_POINTER;
    std::lock_guard<std::recursive_mutex> l(mu);
    if (out.empty()) { *pp = nullptr; return drained ? AMF_EOF : AMF_REPEAT; }
    BufferImpl *b = out.front(); out.pop_front();
    *pp = b; return AMF_OK;
}

/* ------------------------------------------------------------------------ factory */
struct Factory : AMFFactory {
    const wchar_t *cache = L"";
    AMF_RESULT AMF_STD_CALL CreateContext(AMFContext **pp) override { alog("CreateContext"); if (!pp) return AMF_INVALID_POINTER; *pp = new Context; return AMF_OK; }
    AMF_RESULT AMF_STD_CALL CreateComponent(AMFContext *c, const wchar_t *id, AMFComponent **pp) override
    {
        alog("CreateComponent %s", W8(id).c_str());
        if (!c || !id || !pp) return AMF_INVALID_POINTER;
        uint32_t codec;
        if (!wcscmp(id, AMFVideoEncoderVCE_AVC)) codec = PLH_ENC_CODEC_H264;
        else if (!wcscmp(id, AMFVideoEncoder_HEVC)) codec = PLH_ENC_CODEC_HEVC;
        else if (!wcscmp(id, AMFVideoEncoder_AV1) || !wcscmp(id, L"AMFVideoEncoder_AV1")) codec = PLH_ENC_CODEC_AV1;
        else { alog("component not implemented : %s", W8(id).c_str()); *pp = nullptr; return AMF_NOT_FOUND; }
        *pp = new Encoder(static_cast<Context *>(c), codec); return AMF_OK;
    }
    AMF_RESULT AMF_STD_CALL SetCacheFolder(const wchar_t *) override { return AMF_OK; }
    const wchar_t *AMF_STD_CALL GetCacheFolder() override { return cache; }
    AMF_RESULT AMF_STD_CALL GetDebug(AMFDebug **) override { return AMF_NOT_SUPPORTED; }
    AMF_RESULT AMF_STD_CALL GetTrace(AMFTrace **) override { return AMF_NOT_SUPPORTED; }
    AMF_RESULT AMF_STD_CALL GetPrograms(AMFPrograms **) override { return AMF_NOT_SUPPORTED; }
};
static Factory g_factory;

extern "C" {
__declspec(dllexport) AMF_RESULT AMF_CDECL_CALL AMFQueryVersion(amf_uint64 *v)
{
    alog("AMFQueryVersion");
    if (!v) return AMF_INVALID_POINTER;
    *v = AMF_FULL_VERSION; return AMF_OK;
}
__declspec(dllexport) AMF_RESULT AMF_CDECL_CALL AMFInit(amf_uint64 version, AMFFactory **pp)
{
    alog("AMFInit version=%llx", (unsigned long long)version);
    if (!pp) return AMF_INVALID_POINTER;
    *pp = &g_factory; return AMF_OK;
}
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(hinst);
    return TRUE;
}
