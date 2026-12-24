/*
 * plh_dxgi.c — dxgi.dll proxy. Owner: capture.
 * Delegates everything to DXVK's dxgi (renamed dxgi_dxvk.dll in the dedicated prefix) and provides
 * IDXGIOutput1::DuplicateOutput / IDXGIOutput5::DuplicateOutput1 by replacing these two
 * entries of the DXVK output class vtable (in process memory only),
 * wired to the plh-bridge capture service (CPU copy shm -> UpdateSubresource).
 * Only public Windows APIs are implemented; no Parsec binary is touched.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>
#include "../../bridge/client/plh_client.h"
#include "plh_trace.h"

#define MAXDUP 16
#define MAXRECT 64
#define CURMAX 256

static const GUID PLH_CAP_FRAME_TAG_GUID = PLH_CAP_FRAME_TAG_GUID_INIT;

static void plog(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)(sizeof b - 2)) n = (int)(sizeof b - 2) - 1;
    b[n] = '\n'; b[n + 1] = 0;
    fputs("plh-dxgi: ", stderr); fputs(b, stderr); fflush(stderr);
}

/* PLH_DXGI_DIAG=1: per-duplication lifetime, non-S_OK results, GetDesc/GetDesc1/EnumOutputs values (default off) */
static int g_diag = -1;
static int diag_on(void)
{
    if (g_diag < 0) { char b[8]; g_diag = GetEnvironmentVariableA("PLH_DXGI_DIAG", b, sizeof b) > 0 && b[0] != '0'; }
    return g_diag;
}
#define dlog(...) do { if (diag_on()) plog("DIAG " __VA_ARGS__); } while (0)

/* ---------- real DXVK ---------- */
typedef HRESULT (WINAPI *pf_cf)(REFIID, void **);
typedef HRESULT (WINAPI *pf_cf2)(UINT, REFIID, void **);
typedef HRESULT (WINAPI *pf_v)(void);
typedef HRESULT (WINAPI *pf_dbg)(UINT, REFIID, void **);
static HMODULE g_real;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static void install_patch(IUnknown *factory);

static BOOL CALLBACK load_real(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                       (LPCWSTR)&install_patch, &self);
    WCHAR path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n + 15 >= MAX_PATH) {
        plog("ERROR: system dir too long");
        return TRUE;
    }
    wcscpy(path + n, L"\\dxgi_dxvk.dll");
    g_real = LoadLibraryW(path);
    if (!g_real) plog("ERROR: %ls not found (err %lu)", path, GetLastError());
    return TRUE;
}
static FARPROC real(const char *name)
{
    InitOnceExecuteOnce(&g_once, load_real, NULL, NULL);
    return g_real ? GetProcAddress(g_real, name) : NULL;
}

/* ---------- bridge ---------- */
struct dup;
struct conn_ref {
    struct plh_conn *c;
    volatile LONG    ref;
    volatile LONG    dead;
};

static void vout_unref(void);
static void redirect_sync(struct conn_ref *cr);
static int is_placeholder(void *o);
static CRITICAL_SECTION g_lock;      /* protects g_dups, g_cref, g_vd, g_vd_state, g_vd_evt, g_ph, g_vout_* */
static struct dup *g_dups[MAXDUP];
static struct conn_ref *g_cref;
static struct plh_display_state g_vd_state;
static int g_vd_state_valid;
static int g_vd_state_dirty;
static HANDLE g_vd_evt;
static INIT_ONCE g_lock_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK lock_init(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)p; (void)c; InitializeCriticalSection(&g_lock); return TRUE; }
static void glock(void) { InitOnceExecuteOnce(&g_lock_once, lock_init, NULL, NULL); EnterCriticalSection(&g_lock); }

static void conn_ref_put(struct conn_ref *cr)
{
    if (!cr) return;
    if (InterlockedDecrement(&cr->ref) == 0) {
        plh_conn_close(cr->c);
        free(cr);
    }
}

struct dup {
    IDXGIOutputDuplication iface;
    LONG ref;
    struct conn_ref *conn;
    struct plh_cap_open_reply rep;
    struct plh_shm_map shm;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ID3D10Multithread *mt;
    ID3D11Texture2D *tex;
    DXGI_OUTDUPL_DESC desc;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    int got_first, have_frame, mouse_pending, acquired, acquiring, cur_has_frame, closing;
    uint32_t pend_slot, pend_w, pend_h, pend_stride, pend_nrect, accumulated;
    uint64_t pend_frame_id;
    uint32_t pend_flags;
    RECT rects[MAXRECT], cur_rects[MAXRECT];
    uint32_t cur_nrect;
    LARGE_INTEGER last_present, last_mouse;
    int cur_visible; int cur_x, cur_y, cur_hot_x, cur_hot_y; uint32_t cur_w, cur_h;
    uint8_t *shape; int shape_known, shape_dirty;
    uint32_t rep_state;
    int redirect;                  /* F2: an input redirect is active for this duplication */
    struct plh_redirect redir;     /* F2: Windows rect -> KWin rect */
    int virt;                      /* duplicates the bridge virtual output (holds a vout reference) */
    /* diagnostics (PLH_DXGI_DIAG) */
    ULONGLONG t_open, t_first_acq, t_last_acq, t_last_rel;
    LONG n_acq_ok;
    volatile LONG n_acq_timeout, n_acq_other;
    LONG n_relframe, n_relframe_bad, n_dirty, n_move, n_shape, n_other_calls;
    const char *last_call; DWORD last_tid; DWORD open_tid;
    char out_name[96]; void *out_obj;
};
#define DUP(p) ((struct dup *)(p))

/* Cursor-path counters, logged every 5 s (plog) so a real Parsec session shows which cursor calls it makes. */
static struct {
    volatile LONG acq, acq_mouse, acq_vis, acq_shape_sz, shape_calls, shape_ok, shape_more, ev_cursor, ev_shape, ev_hidden, logged;
    volatile LONGLONG last;
} g_cs;

static void cursor_stats(void)
{
    LONGLONG now = (LONGLONG)GetTickCount64();
    LONGLONG prev = InterlockedCompareExchange64(&g_cs.last, 0, 0);
    if (!prev) {
        InterlockedCompareExchange64(&g_cs.last, now, 0);
        return;
    }
    if (now - prev < 5000 || !g_cs.acq) return;
    if (InterlockedCompareExchange64(&g_cs.last, now, prev) != prev) return;
    plog("cursor stats: acquire=%ld with_mouse_update=%ld visible=%ld shape_size_reported=%ld | GetFramePointerShape calls=%ld ok=%ld more_data=%ld | bridge events cursor=%ld new_shape=%ld hidden=%ld",
         g_cs.acq, g_cs.acq_mouse, g_cs.acq_vis, g_cs.acq_shape_sz, g_cs.shape_calls, g_cs.shape_ok, g_cs.shape_more, g_cs.ev_cursor, g_cs.ev_shape, g_cs.ev_hidden);
}

static void release_slot_conn(struct conn_ref *cr, uint32_t sid, uint32_t slot)
{
    if (!cr || InterlockedCompareExchange(&cr->dead, 0, 0)) return;
    struct plh_cap_release r = { sid, slot };
    plh_conn_send(cr->c, PLH_MSG_CAP_RELEASE, &r, sizeof r);
}

static void release_slot(struct dup *d, uint32_t slot)
{
    release_slot_conn(d->conn, d->rep.stream_id, slot);
}

static void on_event(void *u, const struct plh_msg_hdr *h, const void *p)
{
    struct conn_ref *cr = (struct conn_ref *)u;
    if (!h) return;
    if (h->type == PLH_MSG_BYE) {
        if (cr) InterlockedExchange(&cr->dead, 1);
        glock();
        for (int i = 0; i < MAXDUP; i++) {
            struct dup *d = g_dups[i];
            if (!d || (cr && d->conn != cr)) continue;
            EnterCriticalSection(&d->cs);
            d->closing = 1;
            WakeAllConditionVariable(&d->cv);
            LeaveCriticalSection(&d->cs);
        }
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (h->type == PLH_MSG_DISPLAY_STATE) {
        if (p && h->size >= sizeof(struct plh_display_state)) {
            const struct plh_display_state *st = p;
            glock();
            g_vd_state = *st;
            g_vd_state_valid = 1;
            g_vd_state_dirty = 1;
            HANDLE ev = g_vd_evt;
            LeaveCriticalSection(&g_lock);
            if (ev) SetEvent(ev);
        }
        return;
    }
    if (!p || h->size < sizeof(uint32_t)) return;
    uint32_t sid = *(const uint32_t *)p;
    int need_rel = 0;
    uint32_t rel_slot = 0;

    struct dup *d = NULL;
    glock();
    for (int i = 0; i < MAXDUP; i++)
        if (g_dups[i] && g_dups[i]->rep.stream_id == sid && (!cr || g_dups[i]->conn == cr)) { d = g_dups[i]; break; }
    if (!d) {
        if (h->type == PLH_MSG_CAP_FRAME && h->size >= sizeof(struct plh_cap_frame)) {
            need_rel = 1;
            rel_slot = ((const struct plh_cap_frame *)p)->slot;
        }
        LeaveCriticalSection(&g_lock);
        if (need_rel) release_slot_conn(cr, sid, rel_slot);
        return;
    }
    EnterCriticalSection(&d->cs);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (h->type == PLH_MSG_CAP_FRAME) {
        if (h->size >= sizeof(struct plh_cap_frame)) {
            const struct plh_cap_frame *f = p;
            uint64_t slot_end = d->rep.slot_offset + (uint64_t)(f->slot + 1) * d->rep.slot_size;
            if (f->slot < d->rep.slot_count && d->shm.ptr &&
                slot_end <= d->shm.size && (uint64_t)f->stride * f->height <= d->rep.slot_size) {
                int had_pending = d->have_frame;
                if (had_pending) { need_rel = 1; rel_slot = d->pend_slot; } /* older: released outside locks */
                d->accumulated += 1 + f->dropped;
                d->have_frame = 1; d->pend_slot = f->slot;
                d->pend_w = f->width; d->pend_h = f->height; d->pend_stride = f->stride;
                d->pend_frame_id = f->frame_id; d->pend_flags = f->flags;
                uint32_t n = f->dirty_count; if (n > MAXRECT) n = 0;
                const struct plh_rect *r = (const struct plh_rect *)(f + 1);
                if (h->size < sizeof *f + (size_t)n * sizeof *r) n = 0;
                if (had_pending || f->dropped > 0) n = 0; /* intermediate frame(s) skipped: full upload */
                d->pend_nrect = n;
                for (uint32_t i = 0; i < n; i++) d->rects[i] = (RECT){ r[i].left, r[i].top, r[i].right, r[i].bottom };
                d->last_present = now;
                WakeAllConditionVariable(&d->cv);
            } else {
                need_rel = 1;
                rel_slot = f->slot;
            }
        }
    } else if (h->type == PLH_MSG_CAP_CURSOR) {
        if (h->size >= sizeof(struct plh_cap_cursor)) {
            const struct plh_cap_cursor *c = p;
            InterlockedIncrement(&g_cs.ev_cursor);
            if (!c->visible) InterlockedIncrement(&g_cs.ev_hidden);
            if (c->shape_changed) InterlockedIncrement(&g_cs.ev_shape);
            d->cur_visible = (int)c->visible; d->last_mouse = now;
            d->cur_x = c->x - c->hot_x; d->cur_y = c->y - c->hot_y;
            if (c->shape_changed && c->width && c->height && c->width <= CURMAX && c->height <= CURMAX) {
                size_t cbytes = (size_t)c->width * c->height * 4;
                uint64_t coff = d->rep.cursor_offset + (uint64_t)(c->shape_serial & 1) * d->rep.cursor_size;
                if (d->shm.ptr && cbytes <= d->rep.cursor_size && coff <= d->shm.size && cbytes <= d->shm.size - coff) {
                    const uint8_t *src = (const uint8_t *)d->shm.ptr + coff;
                    if (!d->shape) d->shape = malloc(CURMAX * CURMAX * 4);
                    if (d->shape) { memcpy(d->shape, src, cbytes); d->shape_known = d->shape_dirty = 1; }
                    d->cur_w = c->width; d->cur_h = c->height; d->cur_hot_x = c->hot_x; d->cur_hot_y = c->hot_y;
                }
            }
            if (InterlockedIncrement(&g_cs.logged) <= 6)
                plog("cursor event: visible=%d pointer=%d,%d hot=%d,%d shape=%ux%u changed=%d -> DXGI Position(top-left)=%d,%d Visible=%d; first px BGRA=%02x%02x%02x%02x",
                     c->visible, c->x, c->y, c->hot_x, c->hot_y, d->cur_w, d->cur_h, c->shape_changed, d->cur_x, d->cur_y, d->cur_visible,
                     d->shape ? d->shape[0] : 0, d->shape ? d->shape[1] : 0, d->shape ? d->shape[2] : 0, d->shape ? d->shape[3] : 0);
            d->mouse_pending = 1;
            WakeAllConditionVariable(&d->cv);
        }
    } else if (h->type == PLH_MSG_CAP_STATE) {
        if (h->size >= sizeof(struct plh_cap_state)) {
            const struct plh_cap_state *st = p;
            d->rep_state = st->state;
            if (st->state == PLH_CAP_STATE_STREAMING && d->got_first) {
                /* Stream recovered / failed over onto a new output: force full upload on next frame. */
                d->got_first = 0;
            } else if (st->state == PLH_CAP_STATE_CLOSED || st->state == PLH_CAP_STATE_ERROR) {
                d->closing = 1;
                WakeAllConditionVariable(&d->cv);
            }
        }
    }
    LeaveCriticalSection(&d->cs);
    LeaveCriticalSection(&g_lock);
    if (need_rel) release_slot_conn(cr, sid, rel_slot);
}

static struct conn_ref *bridge(void)
{
    struct conn_ref *old = NULL;
    glock();
    if (g_cref && InterlockedCompareExchange(&g_cref->dead, 0, 0)) {
        old = g_cref;
        g_cref = NULL;
    }
    if (g_cref) {
        struct conn_ref *cr = g_cref;
        InterlockedIncrement(&cr->ref);
        LeaveCriticalSection(&g_lock);
        if (old) conn_ref_put(old);
        return cr;
    }
    LeaveCriticalSection(&g_lock);
    if (old) conn_ref_put(old);

    struct plh_conn *c = NULL;
    int r = plh_conn_open(&c, PLH_CLIENT_DXGI, "plh-dxgi", NULL);
    if (r) {
        plog("cannot connect to the bridge (%d): DuplicateOutput will fail", r);
        return NULL;
    }
    struct conn_ref *ncr = calloc(1, sizeof *ncr);
    if (!ncr) { plh_conn_close(c); return NULL; }
    ncr->c = c;
    ncr->ref = 2; /* 1 for g_cref, 1 for caller */
    plh_conn_set_event_cb(c, on_event, ncr);
    plh_conn_start_reader(c);

    glock();
    if (!g_cref) {
        g_cref = ncr;
        LeaveCriticalSection(&g_lock);
        return ncr;
    }
    struct conn_ref *existing = g_cref;
    InterlockedIncrement(&existing->ref);
    LeaveCriticalSection(&g_lock);
    /* Another thread connected first: drop both refs on ncr */
    InterlockedDecrement(&ncr->ref);
    conn_ref_put(ncr);
    return existing;
}

/* ---------- IDXGIOutputDuplication ---------- */
static HRESULT STDMETHODCALLTYPE d_QI(IDXGIOutputDuplication *s, REFIID riid, void **o)
{
    if (!o) return E_POINTER;
    if (!riid) { *o = NULL; return E_INVALIDARG; }
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDXGIObject) || IsEqualIID(riid, &IID_IDXGIOutputDuplication)) {
        *o = s; IDXGIOutputDuplication_AddRef(s); return S_OK;
    }
    *o = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE d_AddRef(IDXGIOutputDuplication *s) { return (ULONG)InterlockedIncrement(&DUP(s)->ref); }
static ULONG STDMETHODCALLTYPE d_Release(IDXGIOutputDuplication *s)
{
    struct dup *d = DUP(s);
    LONG r = InterlockedDecrement(&d->ref);
    if (r) return (ULONG)r;
    if (diag_on()) {
        ULONGLONG now = GetTickCount64();
        dlog("stream %u (%s, out %p) RELEASED by tid %lu (opened by tid %lu): lifetime %llu ms, acquire ok=%ld timeout=%ld other=%ld, ReleaseFrame ok=%ld bad=%ld, "
             "dirty=%ld move=%ld shape=%ld; frame held at release=%d; last call %s (tid %lu) %llu ms ago; last acquire %llu ms ago",
             d->rep.stream_id, d->out_name, d->out_obj, (unsigned long)GetCurrentThreadId(), (unsigned long)d->open_tid, (unsigned long long)(now - d->t_open),
             d->n_acq_ok, (long)d->n_acq_timeout, (long)d->n_acq_other, d->n_relframe, d->n_relframe_bad, d->n_dirty, d->n_move, d->n_shape, d->acquired,
             d->last_call ? d->last_call : "(none)", (unsigned long)d->last_tid, (unsigned long long)(now - (d->t_last_acq ? d->t_last_acq : d->t_open)),
             (unsigned long long)(d->t_last_acq ? now - d->t_last_acq : 0));
    }
    glock();
    for (int i = 0; i < MAXDUP; i++) if (g_dups[i] == d) g_dups[i] = NULL;
    LeaveCriticalSection(&g_lock);
    if (d->conn && !InterlockedCompareExchange(&d->conn->dead, 0, 0)) {
        struct plh_cap_stream_ref sr = { d->rep.stream_id, 0 };
        plh_conn_request(d->conn->c, PLH_MSG_CAP_CLOSE, &sr, sizeof sr, NULL, 0, NULL, 2000);
    }
    if (d->redirect) redirect_sync(d->conn);
    conn_ref_put(d->conn);
    plh_shm_unmap(&d->shm);
    if (d->tex) ID3D11Texture2D_Release(d->tex);
    if (d->mt) ID3D10Multithread_Release(d->mt);
    if (d->ctx) ID3D11DeviceContext_Release(d->ctx);
    if (d->dev) ID3D11Device_Release(d->dev);
    if (d->virt) vout_unref();
    DeleteCriticalSection(&d->cs);
    free(d->shape); free(d);
    return 0;
}
static HRESULT STDMETHODCALLTYPE d_SetPD(IDXGIOutputDuplication *s, REFGUID g, UINT n, const void *p) { (void)s; (void)g; (void)n; (void)p; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_SetPDI(IDXGIOutputDuplication *s, REFGUID g, const IUnknown *p) { (void)s; (void)g; (void)p; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_GetPD(IDXGIOutputDuplication *s, REFGUID g, UINT *n, void *p) { (void)s; (void)g; (void)n; (void)p; return DXGI_ERROR_NOT_FOUND; }
static HRESULT STDMETHODCALLTYPE d_GetParent(IDXGIOutputDuplication *s, REFIID r, void **p) { (void)s; (void)r; if (!p) return E_POINTER; *p = NULL; return E_NOINTERFACE; }
static void STDMETHODCALLTYPE d_GetDesc(IDXGIOutputDuplication *s, DXGI_OUTDUPL_DESC *o) { if (!o) return; *o = DUP(s)->desc; }

static HRESULT STDMETHODCALLTYPE d_Acquire(IDXGIOutputDuplication *s, UINT timeout, DXGI_OUTDUPL_FRAME_INFO *fi, IDXGIResource **res)
{
    struct dup *d = DUP(s);
    if (!fi || !res) return E_INVALIDARG;
    memset(fi, 0, sizeof *fi); *res = NULL;
    EnterCriticalSection(&d->cs);
    d->last_call = "AcquireNextFrame"; d->last_tid = GetCurrentThreadId();
    if (d->acquired || d->acquiring) {
        LeaveCriticalSection(&d->cs);
        InterlockedIncrement(&d->n_acq_other);
        dlog("stream %u AcquireNextFrame -> INVALID_CALL (previous frame not released)", d->rep.stream_id);
        return DXGI_ERROR_INVALID_CALL;
    }
    ULONGLONG t0 = GetTickCount64();
    while (!d->have_frame && !(d->mouse_pending && d->got_first) && !d->closing) {
        DWORD wait_ms = INFINITE;
        if (timeout != INFINITE) {
            ULONGLONG el = GetTickCount64() - t0;
            if (el >= timeout) {
                LeaveCriticalSection(&d->cs);
                LONG nt = InterlockedIncrement(&d->n_acq_timeout);
                if (nt <= 3) dlog("stream %u AcquireNextFrame(%u ms) -> WAIT_TIMEOUT (#%ld, frames so far %ld)", d->rep.stream_id, timeout, nt, d->n_acq_ok);
                return DXGI_ERROR_WAIT_TIMEOUT;
            }
            wait_ms = (DWORD)(timeout - el);
        }
        SleepConditionVariableCS(&d->cv, &d->cs, wait_ms);
    }
    if (d->closing) {
        LeaveCriticalSection(&d->cs);
        InterlockedIncrement(&d->n_acq_other);
        dlog("stream %u AcquireNextFrame -> ACCESS_LOST (closing)", d->rep.stream_id);
        return DXGI_ERROR_ACCESS_LOST;
    }

    /* Claim the pending frame/mouse metadata under d->cs, then release d->cs before GPU upload & IPC. */
    d->acquiring = 1;
    int got_frame = d->have_frame;
    int had_first = d->got_first;
    uint32_t slot = 0, fw = 0, fh = 0, fstride = 0;
    uint64_t frame_id = 0;
    uint32_t fflags = 0;
    uint32_t nrect = 0;
    RECT local_rects[MAXRECT];
    if (got_frame) {
        slot = d->pend_slot;
        fw = d->pend_w;
        fh = d->pend_h;
        fstride = d->pend_stride;
        frame_id = d->pend_frame_id;
        fflags = d->pend_flags;
        d->have_frame = 0;
        d->got_first = 1;
        d->cur_has_frame = 1;
        fi->LastPresentTime = d->last_present;
        fi->AccumulatedFrames = d->accumulated;
        d->accumulated = 0;
        d->cur_nrect = d->pend_nrect;
        nrect = d->cur_nrect;
        if (nrect) {
            memcpy(d->cur_rects, d->rects, nrect * sizeof(RECT));
            memcpy(local_rects, d->rects, nrect * sizeof(RECT));
        }
    } else {
        d->cur_has_frame = 0;
        d->cur_nrect = 0;
    }
    int got_mouse = d->mouse_pending;
    if (got_mouse) {
        fi->LastMouseUpdateTime = d->last_mouse;
        d->mouse_pending = 0;
    }
    int cur_vis = d->cur_visible;
    fi->PointerPosition.Visible = cur_vis;
    fi->PointerPosition.Position = (POINT){ d->cur_x, d->cur_y };
    if (got_mouse && d->shape_dirty) {
        fi->PointerShapeBufferSize = d->cur_w * 4 * d->cur_h;
        InterlockedIncrement(&g_cs.acq_shape_sz);
    }
    UINT nr = nrect ? nrect : 1;
    fi->TotalMetadataBufferSize = got_frame ? nr * sizeof(RECT) : 0;
    uint32_t desc_w = d->desc.ModeDesc.Width, desc_h = d->desc.ModeDesc.Height;
    LeaveCriticalSection(&d->cs);

    if (got_frame) {
        if (slot < d->rep.slot_count && d->shm.ptr &&
            d->rep.slot_offset + (uint64_t)(slot + 1) * d->rep.slot_size <= d->shm.size &&
            (uint64_t)fstride * fh <= d->rep.slot_size) {
            const uint8_t *px = (const uint8_t *)d->shm.ptr + d->rep.slot_offset + (uint64_t)slot * d->rep.slot_size;
            if (fw == desc_w && fh == desc_h) {
                if (d->mt) ID3D10Multithread_Enter(d->mt);
                if (had_first && nrect > 0) {
                    for (uint32_t i = 0; i < nrect; i++) {
                        LONG l = local_rects[i].left, t = local_rects[i].top;
                        LONG r = local_rects[i].right, b = local_rects[i].bottom;
                        if (l < 0) l = 0;
                        if (t < 0) t = 0;
                        if (r > (LONG)fw) r = (LONG)fw;
                        if (b > (LONG)fh) b = (LONG)fh;
                        if (r <= l || b <= t) continue;
                        D3D11_BOX box = { (UINT)l, (UINT)t, 0, (UINT)r, (UINT)b, 1 };
                        ID3D11DeviceContext_UpdateSubresource(
                            d->ctx, (ID3D11Resource *)d->tex, 0, &box,
                            px + (size_t)t * fstride + (size_t)l * 4, fstride, 0);
                    }
                } else {
                    ID3D11DeviceContext_UpdateSubresource(d->ctx, (ID3D11Resource *)d->tex, 0, NULL, px, fstride, 0);
                }
                struct plh_cap_frame_tag tag = { frame_id, fw, fh, d->rep.format, fflags };
                ID3D11Texture2D_SetPrivateData(d->tex, &PLH_CAP_FRAME_TAG_GUID, sizeof tag, &tag);
                if (d->mt) ID3D10Multithread_Leave(d->mt);
            } else {
                plog("frame size %ux%u != %ux%u: ignored", fw, fh, desc_w, desc_h);
            }
        }
        release_slot(d, slot);
    }

    InterlockedIncrement(&g_cs.acq);
    if (fi->LastMouseUpdateTime.QuadPart) InterlockedIncrement(&g_cs.acq_mouse);
    if (cur_vis) InterlockedIncrement(&g_cs.acq_vis);
    cursor_stats();

    HRESULT qh = ID3D11Texture2D_QueryInterface(d->tex, &IID_IDXGIResource, (void **)res);

    EnterCriticalSection(&d->cs);
    d->acquiring = 0;
    if (SUCCEEDED(qh)) {
        d->acquired = 1;
        d->t_last_acq = GetTickCount64();
        if (!d->t_first_acq) d->t_first_acq = d->t_last_acq;
        d->n_acq_ok++;
        if (d->n_acq_ok <= 8)
            dlog("stream %u AcquireNextFrame #%ld ok: accumulated=%u present=%lld mouse=%lld metadata=%u ptr_vis=%d shape_sz=%u have_dirty=%u",
                 d->rep.stream_id, d->n_acq_ok, (unsigned)fi->AccumulatedFrames, (long long)fi->LastPresentTime.QuadPart,
                 (long long)fi->LastMouseUpdateTime.QuadPart, (unsigned)fi->TotalMetadataBufferSize, (int)fi->PointerPosition.Visible,
                 (unsigned)fi->PointerShapeBufferSize, nrect);
    } else {
        InterlockedIncrement(&d->n_acq_other);
    }
    LeaveCriticalSection(&d->cs);

    static volatile LONG nq;
    if (plh_trace_enabled() && qh == S_OK && InterlockedIncrement(&nq) <= 3) {
        void *x = NULL; HANDLE sh = NULL;
        HRESULT h1 = ID3D11Texture2D_QueryInterface(d->tex, &IID_IDXGIKeyedMutex, &x); if (x) IUnknown_Release((IUnknown *)x);
        x = NULL; HRESULT h2 = ID3D11Texture2D_QueryInterface(d->tex, &IID_IDXGIResource1, &x); if (x) IUnknown_Release((IUnknown *)x);
        HRESULT h3 = IDXGIResource_GetSharedHandle(*res, &sh);
        plh_trace_msg("Acquire : resource %p ; QI KeyedMutex=0x%08lx IDXGIResource1=0x%08lx GetSharedHandle=0x%08lx handle=%p", (void *)d->tex, h1, h2, h3, sh);
    }
    return qh;
}
static HRESULT STDMETHODCALLTYPE d_Release_Frame(IDXGIOutputDuplication *s)
{
    struct dup *d = DUP(s);
    EnterCriticalSection(&d->cs);
    int a = d->acquired; d->acquired = 0;
    d->last_call = "ReleaseFrame"; d->last_tid = GetCurrentThreadId(); d->t_last_rel = GetTickCount64();
    if (a) d->n_relframe++; else { d->n_relframe_bad++; dlog("stream %u ReleaseFrame -> INVALID_CALL (no frame held)", d->rep.stream_id); }
    LeaveCriticalSection(&d->cs);
    return a ? S_OK : DXGI_ERROR_INVALID_CALL;
}
static HRESULT STDMETHODCALLTYPE d_DirtyRects(IDXGIOutputDuplication *s, UINT cap, RECT *buf, UINT *req)
{
    struct dup *d = DUP(s);
    if (!req) return E_INVALIDARG;
    EnterCriticalSection(&d->cs);
    HRESULT hr = S_OK;
    UINT need = 0;
    d->n_dirty++; d->last_call = "GetFrameDirtyRects";
    if (!d->acquired) {
        *req = 0;
        hr = DXGI_ERROR_INVALID_CALL;
    } else if (!d->cur_has_frame) {
        *req = 0;
        hr = S_OK;
    } else {
        UINT n = d->cur_nrect ? d->cur_nrect : 1;
        need = n * sizeof(RECT);
        *req = need;
        if (cap < need || !buf) hr = DXGI_ERROR_MORE_DATA;
        else if (d->cur_nrect) memcpy(buf, d->cur_rects, need);
        else buf[0] = (RECT){ 0, 0, (LONG)d->desc.ModeDesc.Width, (LONG)d->desc.ModeDesc.Height };
    }
    if (hr != S_OK && d->n_dirty <= 6) dlog("stream %u GetFrameDirtyRects(cap=%u) -> 0x%08lx (need %u)", d->rep.stream_id, cap, hr, need);
    LeaveCriticalSection(&d->cs);
    return hr;
}
static HRESULT STDMETHODCALLTYPE d_MoveRects(IDXGIOutputDuplication *s, UINT cap, DXGI_OUTDUPL_MOVE_RECT *buf, UINT *req)
{
    struct dup *d = DUP(s);
    (void)cap; (void)buf;
    if (!req) return E_INVALIDARG;
    *req = 0;
    EnterCriticalSection(&d->cs);
    d->n_move++; d->last_call = "GetFrameMoveRects";
    int acq = d->acquired;
    LeaveCriticalSection(&d->cs);
    if (!acq) dlog("stream %u GetFrameMoveRects -> INVALID_CALL (no frame held)", d->rep.stream_id);
    return acq ? S_OK : DXGI_ERROR_INVALID_CALL;
}
static HRESULT STDMETHODCALLTYPE d_PtrShape(IDXGIOutputDuplication *s, UINT cap, void *buf, UINT *req, DXGI_OUTDUPL_POINTER_SHAPE_INFO *info)
{
    struct dup *d = DUP(s);
    if (!req || !info) return E_INVALIDARG;
    EnterCriticalSection(&d->cs);
    HRESULT hr = S_OK;
    InterlockedIncrement(&g_cs.shape_calls); d->n_shape++; d->last_call = "GetFramePointerShape";
    if (!d->shape_known) { *req = 0; memset(info, 0, sizeof *info); hr = S_OK; }
    else {
        UINT need = d->cur_w * 4 * d->cur_h;
        *req = need;
        if (cap < need || !buf) { hr = DXGI_ERROR_MORE_DATA; InterlockedIncrement(&g_cs.shape_more); }
        else {
            InterlockedIncrement(&g_cs.shape_ok);
            memcpy(buf, d->shape, need);
            info->Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR;
            info->Width = d->cur_w; info->Height = d->cur_h; info->Pitch = d->cur_w * 4;
            info->HotSpot = (POINT){ d->cur_hot_x, d->cur_hot_y };
            d->shape_dirty = 0;
        }
    }
    LeaveCriticalSection(&d->cs);
    return hr;
}
static HRESULT STDMETHODCALLTYPE d_Map(IDXGIOutputDuplication *s, DXGI_MAPPED_RECT *m) { (void)s; (void)m; return DXGI_ERROR_UNSUPPORTED; }
static HRESULT STDMETHODCALLTYPE d_Unmap(IDXGIOutputDuplication *s) { (void)s; return DXGI_ERROR_INVALID_CALL; }

static const IDXGIOutputDuplicationVtbl g_dvtbl = {
    d_QI, d_AddRef, d_Release, d_SetPD, d_SetPDI, d_GetPD, d_GetParent, d_GetDesc,
    d_Acquire, d_DirtyRects, d_MoveRects, d_PtrShape, d_Map, d_Unmap, d_Release_Frame,
};

/* ---------- matching DXVK output <-> bridge output ---------- */
/* Windows translation = KWin - T, with T such that all DXVK outputs (Windows view) coincide
 * with the bridge outputs (KWin view): derived from the real layout, never hard-coded. */
static int match_output(IDXGIOutput *out, const struct plh_cap_output *bo, int nb, int *which, int *txo, int *tyo)
{
    if (nb <= 0) return 0;
    DXGI_OUTPUT_DESC me;
    if (FAILED(IDXGIOutput_GetDesc(out, &me))) return 0;
    RECT mr = me.DesktopCoordinates;
    RECT all[16]; int na = 0;
    IDXGIAdapter *ad = NULL;
    if (SUCCEEDED(IDXGIOutput_GetParent(out, &IID_IDXGIAdapter, (void **)&ad))) {
        for (UINT i = 0; i < 16; i++) {
            IDXGIOutput *o = NULL;
            if (IDXGIAdapter_EnumOutputs(ad, i, &o) != S_OK) break;
            DXGI_OUTPUT_DESC dd;
            if (!is_placeholder(o) && SUCCEEDED(IDXGIOutput_GetDesc(o, &dd))) all[na++] = dd.DesktopCoordinates;
            IDXGIOutput_Release(o);
        }
        IDXGIAdapter_Release(ad);
    }
    if (!na) all[na++] = mr;
    /* 1. Exact global match: all Wine outputs match bridge outputs under one translation */
    for (int t = 0; t < nb; t++) {              /* hypothesis: bo[t] <-> all[0] */
        int tx = bo[t].x - all[0].left, ty = bo[t].y - all[0].top, ok = 1, hit = -1;
        for (int i = 0; i < na && ok; i++) {
            int f = -1;
            for (int j = 0; j < nb; j++)
                if (bo[j].x - tx == all[i].left && bo[j].y - ty == all[i].top &&
                    (int)bo[j].width == all[i].right - all[i].left && (int)bo[j].height == all[i].bottom - all[i].top) f = j;
            if (f < 0) ok = 0;
            else if (all[i].left == mr.left && all[i].top == mr.top) hit = f;
        }
        if (ok && hit >= 0) { *which = hit; if (txo) *txo = tx; if (tyo) *tyo = ty; plog("Windows->KWin translation = (%d,%d)", tx, ty); return 1; }
    }
    /* 2. Partial best-fit fallback: maximize matched outputs while matching the target output by size */
    int mw = (int)(mr.right - mr.left), mh = (int)(mr.bottom - mr.top);
    int best_hit = -1, best_score = 0, best_tx = 0, best_ty = 0;
    long long best_dist = -1;
    for (int t = 0; t < nb; t++) {
        if ((int)bo[t].width != mw || (int)bo[t].height != mh) continue;
        int tx = bo[t].x - mr.left, ty = bo[t].y - mr.top;
        int score = 0;
        for (int i = 0; i < na; i++) {
            for (int j = 0; j < nb; j++) {
                if (bo[j].x - tx == all[i].left && bo[j].y - ty == all[i].top &&
                    (int)bo[j].width == all[i].right - all[i].left && (int)bo[j].height == all[i].bottom - all[i].top) {
                    score++;
                    break;
                }
            }
        }
        long long dist = llabs((long long)bo[t].x - mr.left) + llabs((long long)bo[t].y - mr.top);
        if (score > best_score || (score == best_score && (best_dist < 0 || dist < best_dist))) {
            best_score = score; best_hit = t; best_tx = tx; best_ty = ty; best_dist = dist;
        }
    }
    if (best_hit >= 0) {
        *which = best_hit; if (txo) *txo = best_tx; if (tyo) *tyo = best_ty;
        plog("Windows->KWin best-fit translation = (%d,%d) (matched %d/%d -> %s)", best_tx, best_ty, best_score, na, bo[best_hit].name);
        return 1;
    }
    /* 3. Individual closest-size + position fallback for the target output */
    int best = 0;
    long long best_cost = -1;
    for (int j = 0; j < nb; j++) {
        long long dw = llabs((long long)bo[j].width - mw);
        long long dh = llabs((long long)bo[j].height - mh);
        long long dx = llabs((long long)bo[j].x - mr.left);
        long long dy = llabs((long long)bo[j].y - mr.top);
        long long cost = (dw + dh) * 10000 + dx + dy;
        if (best_cost < 0 || cost < best_cost) { best_cost = cost; best = j; }
    }
    int tx = bo[best].x - mr.left, ty = bo[best].y - mr.top;
    *which = best; if (txo) *txo = tx; if (tyo) *tyo = ty;
    plog("Windows->KWin individual fallback = (%d,%d) (-> %s)", tx, ty, bo[best].name);
    return 1;
}

/* ---------- virtual display placeholder (F1) ---------- */
/* When the bridge offers the virtual display (PLH_VIRTUAL_DISPLAY=1) and Wine does not list the real output yet,
 * EnumOutputs appends a placeholder: a pinned second instance of DXVK's output 0 whose GetDesc/GetDesc1 are
 * overridden (rect right of Wine's desktop, device name after the last one). DuplicateOutput on it asks the bridge
 * for the KWin virtual output. Once Wine lists the real output (S5: it follows live) the placeholder is dropped
 * and match_output() maps that DXVK output to the virtual bridge output. */
typedef HRESULT (STDMETHODCALLTYPE *enumout_fn)(IDXGIAdapter *, UINT, IDXGIOutput **);
typedef HRESULT (STDMETHODCALLTYPE *getdesc_fn)(IDXGIOutput *, DXGI_OUTPUT_DESC *);
typedef HRESULT (STDMETHODCALLTYPE *getdesc1_fn)(IDXGIOutput6 *, DXGI_OUTPUT_DESC1 *);
static enumout_fn g_orig_enumout;
static getdesc_fn g_orig_getdesc;
static getdesc1_fn g_orig_getdesc1;
static IDXGIAdapter *g_adapter;               /* pinned DXVK adapter 0 */
static LUID g_adapter_luid;
static int g_have_luid;
static IDXGIOutput *g_ph;                     /* pinned placeholder object */
static struct vd_state { int active; RECT rect; WCHAR name[32]; DWORD hz; int real_listed; } g_vd;  /* guarded by g_lock */
static RECT g_def_rect;                       /* Windows rect for PLH_DEFAULT_DISPLAY (guarded by g_lock) */
static int g_have_def_rect;                   /* 1 when g_def_rect is valid */
static LONG g_vout_users;
static ULONGLONG g_grace_deadline;             /* GetTickCount64() after which an idle output may be destroyed */
static int g_grace_armed;                      /* an idle output is waiting for its grace deadline */
static int g_destroying;                      /* a VOUT_DESTROY is in flight (sent outside g_lock) */
static volatile LONG g_watch_started;

static int is_placeholder(void *o)
{
    if (!o) return 0;
    glock();
    void *ph = (void *)g_ph;
    LeaveCriticalSection(&g_lock);
    return o == ph;
}

static HRESULT STDMETHODCALLTYPE my_GetDesc(IDXGIOutput *s, DXGI_OUTPUT_DESC *d)
{
    HRESULT hr = g_orig_getdesc(s, d);
    int ph = is_placeholder(s);
    if (SUCCEEDED(hr) && d && ph) {
        glock();
        wcscpy(d->DeviceName, g_vd.name);
        d->DesktopCoordinates = g_vd.rect;
        d->AttachedToDesktop = TRUE;
        d->Rotation = DXGI_MODE_ROTATION_IDENTITY;
        d->Monitor = NULL;
        LeaveCriticalSection(&g_lock);
    }
    { static volatile LONG n; if (diag_on() && InterlockedIncrement(&n) <= 300) {
        if (SUCCEEDED(hr) && d)
            dlog("IDXGIOutput::GetDesc(%p%s) tid %lu -> 0x%08lx %ls rect %ld,%ld,%ld,%ld attached=%d monitor=%p rot=%d", (void *)s, ph ? " PLACEHOLDER" : "", (unsigned long)GetCurrentThreadId(),
                 hr, d->DeviceName, d->DesktopCoordinates.left, d->DesktopCoordinates.top, d->DesktopCoordinates.right, d->DesktopCoordinates.bottom,
                 (int)d->AttachedToDesktop, (void *)d->Monitor, (int)d->Rotation);
        else
            dlog("IDXGIOutput::GetDesc(%p%s) tid %lu -> 0x%08lx (d=%p)", (void *)s, ph ? " PLACEHOLDER" : "", (unsigned long)GetCurrentThreadId(), hr, (void *)d);
    } }
    return hr;
}
static HRESULT STDMETHODCALLTYPE my_GetDesc1(IDXGIOutput6 *s, DXGI_OUTPUT_DESC1 *d)
{
    HRESULT hr = g_orig_getdesc1(s, d);
    int ph = is_placeholder(s);
    if (SUCCEEDED(hr) && d && ph) {
        glock();
        wcscpy(d->DeviceName, g_vd.name);
        d->DesktopCoordinates = g_vd.rect;
        d->AttachedToDesktop = TRUE;
        d->Rotation = DXGI_MODE_ROTATION_IDENTITY;
        d->Monitor = NULL;
        LeaveCriticalSection(&g_lock);
    }
    { static volatile LONG n; if (diag_on() && InterlockedIncrement(&n) <= 300) {
        if (SUCCEEDED(hr) && d)
            dlog("IDXGIOutput6::GetDesc1(%p%s) tid %lu -> 0x%08lx %ls rect %ld,%ld,%ld,%ld attached=%d monitor=%p cs=%d bits=%u", (void *)s, ph ? " PLACEHOLDER" : "", (unsigned long)GetCurrentThreadId(),
                 hr, d->DeviceName, d->DesktopCoordinates.left, d->DesktopCoordinates.top, d->DesktopCoordinates.right, d->DesktopCoordinates.bottom,
                 (int)d->AttachedToDesktop, (void *)d->Monitor, (int)d->ColorSpace, d->BitsPerColor);
        else
            dlog("IDXGIOutput6::GetDesc1(%p%s) tid %lu -> 0x%08lx (d=%p)", (void *)s, ph ? " PLACEHOLDER" : "", (unsigned long)GetCurrentThreadId(), hr, (void *)d);
    } }
    return hr;
}

static int adapter_matches(IDXGIAdapter *s)
{
    if (g_have_luid) {
        DXGI_ADAPTER_DESC ad;
        return SUCCEEDED(IDXGIAdapter_GetDesc(s, &ad)) &&
               ad.AdapterLuid.LowPart == g_adapter_luid.LowPart &&
               ad.AdapterLuid.HighPart == g_adapter_luid.HighPart;
    }
    return s == g_adapter;
}

static int find_default_orig_idx(IDXGIAdapter *s, RECT def_r)
{
    for (UINT k = 0; k < 16; k++) {
        IDXGIOutput *tmp = NULL;
        if (g_orig_enumout(s, k, &tmp) != S_OK || !tmp) break;
        DXGI_OUTPUT_DESC dd;
        int match = SUCCEEDED(g_orig_getdesc(tmp, &dd)) &&
                    dd.DesktopCoordinates.left == def_r.left &&
                    dd.DesktopCoordinates.top == def_r.top &&
                    dd.DesktopCoordinates.right == def_r.right &&
                    dd.DesktopCoordinates.bottom == def_r.bottom;
        IDXGIOutput_Release(tmp);
        if (match) return (int)k;
    }
    return -1;
}

static HRESULT STDMETHODCALLTYPE my_EnumOutputs(IDXGIAdapter *s, UINT i, IDXGIOutput **o)
{
    UINT orig_i = i;
    int have_def = 0;
    RECT def_r = {0};
    glock();
    have_def = g_have_def_rect;
    def_r = g_def_rect;
    LeaveCriticalSection(&g_lock);
    if (have_def && adapter_matches(s)) {
        int def_idx = find_default_orig_idx(s, def_r);
        if (def_idx > 0) {
            if (i == 0) orig_i = (UINT)def_idx;
            else if ((int)i <= def_idx) orig_i = i - 1;
        }
    }
    HRESULT hr = g_orig_enumout(s, orig_i, o);
    { static volatile LONG n; if (diag_on() && InterlockedIncrement(&n) <= 300)
        dlog("IDXGIAdapter::EnumOutputs(%u->%u) tid %lu -> 0x%08lx obj %p", i, orig_i, (unsigned long)GetCurrentThreadId(), hr, (hr == S_OK && o) ? (void *)*o : NULL); }
    if (hr != DXGI_ERROR_NOT_FOUND || !o) return hr;
    if (!adapter_matches(s)) return hr;
    glock();
    int act = g_vd.active;
    LeaveCriticalSection(&g_lock);
    if (!act) return hr;
    if (i > 0) {                                  /* the placeholder directly follows the last real output */
        IDXGIOutput *prev = NULL;
        if (g_orig_enumout(s, i - 1, &prev) != S_OK) return hr;
        IDXGIOutput_Release(prev);
    }
    glock();
    IDXGIOutput *ph = g_ph;
    if (ph) IDXGIOutput_AddRef(ph);
    LeaveCriticalSection(&g_lock);
    if (!ph) {
        IDXGIOutput *base = NULL;
        if (g_orig_enumout(s, 0, &base) == S_OK && base) {
            glock();
            if (!g_ph) {
                g_ph = base; /* keep our reference: pinned forever */
                IDXGIOutput_AddRef(g_ph);
                ph = g_ph;
                base = NULL;
            } else {
                ph = g_ph;
                IDXGIOutput_AddRef(ph);
            }
            LeaveCriticalSection(&g_lock);
            if (base) IDXGIOutput_Release(base);
        }
    }
    if (!ph) return hr;
    *o = ph;
    return S_OK;
}

struct win_mons { RECT r[16]; int n; };
static BOOL CALLBACK collect_monitors_cb(HMONITOR m, HDC dc, LPRECT rc, LPARAM p)
{
    (void)dc;
    struct win_mons *wm = (struct win_mons *)p;
    if (wm->n >= 16) return FALSE;
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(m, &mi)) wm->r[wm->n++] = mi.rcMonitor;
    else if (rc) wm->r[wm->n++] = *rc;
    return TRUE;
}

static int derive_translation_from_rects(const RECT *all, int na, const struct plh_cap_output *bo, int nb, int *txo, int *tyo)
{
    if (na <= 0 || nb <= 0) return 0;
    /* 1. Exact global match */
    for (int t = 0; t < nb; t++) {
        int tx = bo[t].x - all[0].left, ty = bo[t].y - all[0].top, ok = 1;
        for (int i = 0; i < na && ok; i++) {
            int f = -1;
            for (int j = 0; j < nb; j++)
                if (bo[j].x - tx == all[i].left && bo[j].y - ty == all[i].top &&
                    (int)bo[j].width == all[i].right - all[i].left && (int)bo[j].height == all[i].bottom - all[i].top)
                    { f = j; break; }
            if (f < 0) ok = 0;
        }
        if (ok) { *txo = tx; *tyo = ty; return 1; }
    }
    /* 2. Best-fit partial match */
    int mw = (int)(all[0].right - all[0].left), mh = (int)(all[0].bottom - all[0].top);
    int best_hit = -1, best_score = 0, best_tx = 0, best_ty = 0;
    long long best_dist = -1;
    for (int t = 0; t < nb; t++) {
        if ((int)bo[t].width != mw || (int)bo[t].height != mh) continue;
        int tx = bo[t].x - all[0].left, ty = bo[t].y - all[0].top, score = 0;
        for (int i = 0; i < na; i++)
            for (int j = 0; j < nb; j++)
                if (bo[j].x - tx == all[i].left && bo[j].y - ty == all[i].top &&
                    (int)bo[j].width == all[i].right - all[i].left && (int)bo[j].height == all[i].bottom - all[i].top)
                    { score++; break; }
        long long dist = llabs((long long)bo[t].x - all[0].left) + llabs((long long)bo[t].y - all[0].top);
        if (score > best_score || (score == best_score && (best_dist < 0 || dist < best_dist))) {
            best_score = score; best_hit = t; best_tx = tx; best_ty = ty; best_dist = dist;
        }
    }
    if (best_hit >= 0) { *txo = best_tx; *tyo = best_ty; return 1; }
    /* 3. Closest-size fallback against all[0] */
    int best = 0;
    long long best_cost = -1;
    for (int j = 0; j < nb; j++) {
        long long cost = (llabs((long long)bo[j].width - mw) + llabs((long long)bo[j].height - mh)) * 10000 +
                         llabs((long long)bo[j].x - all[0].left) + llabs((long long)bo[j].y - all[0].top);
        if (best_cost < 0 || cost < best_cost) { best_cost = cost; best = j; }
    }
    *txo = bo[best].x - all[0].left;
    *tyo = bo[best].y - all[0].top;
    return 1;
}

static void vd_registry(const struct vd_state *v, int offered)
{
    static struct vd_state last; static int last_off = -1, last_valid;
    HKEY k;
    if (!offered) {
        if (last_valid || last_off != 1) {
            RegDeleteKeyW(HKEY_LOCAL_MACHINE, L"Software\\Wine\\PlhVirtualDisplay");
            if (last_valid && RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Wine\\PlhMonitorNames", 0, KEY_WRITE, &k) == ERROR_SUCCESS) {
                WCHAR old[40]; _snwprintf(old, 40, L"%ld,%ld", last.rect.left, last.rect.top); old[39] = 0;
                RegDeleteValueW(k, old); RegCloseKey(k);
            }
            last_valid = 0; last_off = 1;
        }
        return;
    }
    if (last_valid && !memcmp(&last, v, sizeof last)) return;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Wine\\PlhVirtualDisplay", 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) != ERROR_SUCCESS) {
        plog("virtual display: cannot write the registry key (%lu)", GetLastError());
        return;
    }
    DWORD l = (DWORD)v->rect.left, t = (DWORD)v->rect.top, w = (DWORD)(v->rect.right - v->rect.left), h = (DWORD)(v->rect.bottom - v->rect.top);
    DWORD act = v->real_listed ? 1 : 0;
    RegSetValueExW(k, L"DeviceName", 0, REG_SZ, (const BYTE *)v->name, (DWORD)((wcslen(v->name) + 1) * sizeof(WCHAR)));
    RegSetValueExW(k, L"Left", 0, REG_DWORD, (const BYTE *)&l, 4);
    RegSetValueExW(k, L"Top", 0, REG_DWORD, (const BYTE *)&t, 4);
    RegSetValueExW(k, L"Width", 0, REG_DWORD, (const BYTE *)&w, 4);
    RegSetValueExW(k, L"Height", 0, REG_DWORD, (const BYTE *)&h, 4);
    RegSetValueExW(k, L"RefreshHz", 0, REG_DWORD, (const BYTE *)&v->hz, 4);
    RegSetValueExW(k, L"Active", 0, REG_DWORD, (const BYTE *)&act, 4);
    RegCloseKey(k);
    WCHAR nm[40];                                 /* patch 0005 mechanism: monitor name keyed by "Left,Top" */
    _snwprintf(nm, 40, L"%ld,%ld", v->rect.left, v->rect.top); nm[39] = 0;
    if (last_valid && (last.rect.left != v->rect.left || last.rect.top != v->rect.top)) {
        WCHAR old[40]; _snwprintf(old, 40, L"%ld,%ld", last.rect.left, last.rect.top); old[39] = 0;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Wine\\PlhMonitorNames", 0, KEY_WRITE, &k) == ERROR_SUCCESS) { RegDeleteValueW(k, old); RegCloseKey(k); }
    }
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Wine\\PlhMonitorNames", 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(k, nm, 0, REG_SZ, (const BYTE *)L"Virtual display", sizeof L"Virtual display");
        RegCloseKey(k);
    }
    last = *v; last_valid = 1; last_off = 0;
    plog("virtual display registry: %ls %ld,%ld %lux%lu %luHz Active=%lu", v->name, v->rect.left, v->rect.top, w, h, v->hz, act);
}

/* Updates g_def_rect from PLH_DEFAULT_DISPLAY (connector name, e.g. "DP-2", or "auto"). */
static void update_default_display(const struct plh_cap_output *bo, uint32_t nb, int tx, int ty, int have_t)
{
    static char last_logged[64];
    const char *want = getenv("PLH_DEFAULT_DISPLAY");
    if (!want || !*want || !_stricmp(want, "auto") || !have_t || !bo || nb == 0) {
        glock(); g_have_def_rect = 0; LeaveCriticalSection(&g_lock);
        return;
    }
    for (uint32_t j = 0; j < nb; j++) {
        if (!_stricmp(bo[j].name, want)) {
            RECT r = { bo[j].x - tx, bo[j].y - ty,
                       bo[j].x - tx + (LONG)bo[j].width, bo[j].y - ty + (LONG)bo[j].height };
            glock();
            g_def_rect = r;
            g_have_def_rect = 1;
            LeaveCriticalSection(&g_lock);
            if (_stricmp(last_logged, bo[j].name) != 0) {
                snprintf(last_logged, sizeof last_logged, "%s", bo[j].name);
                plog("default display '%s' -> Windows rect %ld,%ld %ldx%ld",
                     bo[j].name, (long)r.left, (long)r.top,
                     (long)(r.right - r.left), (long)(r.bottom - r.top));
            }
            return;
        }
    }
    glock(); g_have_def_rect = 0; LeaveCriticalSection(&g_lock);
}

/* Applies a bridge DISPLAY_STATE snapshot to the placeholder and Wine registry.
 * Never called from the EnumOutputs hook or the bridge reader thread (uses CAP_LIST_OUTPUTS). */
static void vd_apply_state(const struct plh_display_state *st, struct conn_ref *cr)
{
    if (!st || !cr || !g_adapter) return;
    const char *want_def = getenv("PLH_DEFAULT_DISPLAY");
    int need_def = want_def && *want_def && _stricmp(want_def, "auto") != 0;
    int offer = (st->flags & PLH_DS_OFFER) != 0;
    if (!offer) {
        glock(); g_vd.active = 0; LeaveCriticalSection(&g_lock);
        vd_registry(NULL, 0);
        if (!need_def) {
            glock(); g_have_def_rect = 0; LeaveCriticalSection(&g_lock);
            return;
        }
    }
    struct win_mons wm;
    memset(&wm, 0, sizeof wm);
    EnumDisplayMonitors(NULL, NULL, collect_monitors_cb, (LPARAM)&wm);
    int nwine = wm.n;
    int real_listed = st->virtual_active && nwine > (int)st->real_total;
    /* Windows -> KWin translation directly from live Win32 monitors (never uses stale g_adapter or spams DXVK) */
    int tx = 0, ty = 0, have_t = 0;
    uint32_t nb = 0;
    uint8_t lbuf[sizeof(struct plh_cap_output_list) + 16 * sizeof(struct plh_cap_output)];
    uint32_t ll = 0;
    const struct plh_cap_output *bo = NULL;
    if (!plh_conn_request(cr->c, PLH_MSG_CAP_LIST_OUTPUTS, NULL, 0, lbuf, sizeof lbuf, &ll, 5000) &&
        ll >= sizeof(struct plh_cap_output_list)) {
        const struct plh_cap_output_list *lst = (const void *)lbuf;
        if (lst->count <= 16 && ll >= sizeof(*lst) + (size_t)lst->count * sizeof(struct plh_cap_output)) {
            nb = lst->count;
            bo = (const void *)(lbuf + sizeof *lst);
            if (nb > 0 && nwine > 0)
                have_t = derive_translation_from_rects(wm.r, nwine, bo, (int)nb, &tx, &ty);
        }
    }
    update_default_display(bo, nb, tx, ty, have_t);
    if (!offer) return;
    if (!have_t) {
        plog("virtual display: cannot derive the Windows->KWin translation (nwine=%d nb=%u), placeholder not offered", nwine, nb);
        glock(); g_vd.active = 0; LeaveCriticalSection(&g_lock);
        return;
    }
    struct vd_state v = { 0 };
    int w = (int)st->mode_width, h = (int)st->mode_height;
    int kx = st->real_right, ky = 0;
    if (st->virtual_active) { kx = st->vx; ky = st->vy; w = (int)st->vwidth; h = (int)st->vheight; }
    v.rect = (RECT){ kx - tx, ky - ty, kx - tx + w, ky - ty + h };
    v.hz = st->mode_refresh_mhz / 1000;
    v.real_listed = real_listed;
    _snwprintf(v.name, 32, L"\\\\.\\DISPLAY%d", real_listed ? nwine : nwine + 1);
    v.name[31] = 0;
    v.active = !real_listed;
    glock();
    int was = g_vd.active;
    g_vd = v;
    LeaveCriticalSection(&g_lock);
    if (!was && v.active) plog("virtual display offered: %ls %ld,%ld %dx%d", v.name, v.rect.left, v.rect.top, w, h);
    vd_registry(&v, 1);
}

/* Asks the bridge for the settings and the real layout and updates the placeholder. Never called from the
 * EnumOutputs hook (no recursion); runs at startup and from the watcher thread. */
static void vd_refresh(void)
{
    struct conn_ref *cr = bridge();
    if (!cr || !g_adapter) { conn_ref_put(cr); return; }
    struct plh_display_state st; uint32_t n = 0;
    if (plh_conn_request(cr->c, PLH_MSG_DISPLAY_STATE, NULL, 0, &st, sizeof st, &n, 3000) || n < sizeof st) {
        conn_ref_put(cr);
        return;
    }
    glock();
    g_vd_state = st;
    g_vd_state_valid = 1;
    g_vd_state_dirty = 0;
    LeaveCriticalSection(&g_lock);
    vd_apply_state(&st, cr);
    conn_ref_put(cr);
}

static DWORD WINAPI vd_watcher(void *p)
{
    (void)p;
    for (;;) {
        glock();
        HANDLE ev = g_vd_evt;
        LeaveCriticalSection(&g_lock);
        if (ev) WaitForSingleObject(ev, 5000);
        else Sleep(5000);
        struct plh_display_state st;
        int dirty = 0;
        glock();
        if (g_vd_state_dirty && g_vd_state_valid) {
            st = g_vd_state;
            g_vd_state_dirty = 0;
            dirty = 1;
        }
        LeaveCriticalSection(&g_lock);
        if (dirty) {
            struct conn_ref *cr = bridge();
            if (cr) {
                vd_apply_state(&st, cr);
                conn_ref_put(cr);
            }
        } else {
            vd_refresh();
        }
    }
    return 0;
}

/* Dedicated grace thread (no timer queue: re-arming a fired one-shot timer proved unreliable under
 * Wine). It sleeps on an event with a timeout computed from g_grace_deadline and re-evaluates. */
static HANDLE g_grace_evt;
static DWORD WINAPI grace_thread(LPVOID p)
{
    (void)p;
    for (;;) {
        DWORD wait = INFINITE;
        glock();
        if (g_grace_armed && g_vout_users == 0 && !g_destroying) {
            ULONGLONG now = GetTickCount64();
            if (now >= g_grace_deadline) {
                struct conn_ref *cr = g_cref;
                if (cr && !InterlockedCompareExchange(&cr->dead, 0, 0)) InterlockedIncrement(&cr->ref);
                else cr = NULL;
                g_grace_armed = 0;
                if (cr) {
                    g_destroying = 1;             /* vout_ref waits for the end of the send */
                    LeaveCriticalSection(&g_lock);
                    struct plh_vout_ref ref = { 0, 0 };
                    int r = plh_conn_request(cr->c, PLH_MSG_VOUT_DESTROY, &ref, sizeof ref, NULL, 0, NULL, 3000);
                    plog("virtual output released after the grace period (%d)", r);
                    conn_ref_put(cr);
                    glock(); g_destroying = 0; LeaveCriticalSection(&g_lock);
                    continue;
                }
            } else wait = (DWORD)(g_grace_deadline - now) + 1;
        }
        LeaveCriticalSection(&g_lock);
        WaitForSingleObject(g_grace_evt, wait);
    }
    return 0;
}

static void vout_unref(void)
{
    glock();
    if (--g_vout_users <= 0) {
        g_vout_users = 0;
        g_grace_deadline = GetTickCount64() + 3000;
        g_grace_armed = 1;
        if (!g_grace_evt) {
            g_grace_evt = CreateEventW(NULL, FALSE, FALSE, NULL);
            HANDLE t = g_grace_evt ? CreateThread(NULL, 0, grace_thread, NULL, 0, NULL) : NULL;
            if (t) CloseHandle(t); else plog("grace thread start failed (%lu)", GetLastError());
        }
        if (g_grace_evt) SetEvent(g_grace_evt);
    }
    LeaveCriticalSection(&g_lock);
}

/* F2 trigger: the bridge says every real output is off and PLH_VIRTUAL_DISPLAY_AUTO is on */
static int f2_wanted(struct plh_conn *c)
{
    struct plh_display_state st; uint32_t n = 0;
    if (plh_conn_request(c, PLH_MSG_DISPLAY_STATE, NULL, 0, &st, sizeof st, &n, 3000) || n < sizeof st) return 0;
    return (st.flags & PLH_DS_AUTO) && st.real_on == 0;
}

/* Sends the full combined active F2 redirect table across all g_dups[] (empty table clears it). */
static void redirect_sync(struct conn_ref *cr)
{
    if (!cr || InterlockedCompareExchange(&cr->dead, 0, 0)) return;
    struct {
        struct plh_input_redirect_hdr h;
        struct plh_redirect r[MAXDUP];
    } rd;
    memset(&rd, 0, sizeof rd);
    glock();
    for (int i = 0; i < MAXDUP; i++) {
        if (g_dups[i] && g_dups[i]->redirect && g_dups[i]->conn == cr)
            rd.r[rd.h.count++] = g_dups[i]->redir;
    }
    LeaveCriticalSection(&g_lock);
    uint32_t sz = (uint32_t)(sizeof(rd.h) + rd.h.count * sizeof(rd.r[0]));
    int rc = plh_conn_send(cr->c, PLH_MSG_INPUT_REDIRECT, &rd, sz);
    plog("input redirect synced (%u active entries, rc=%d)", rd.h.count, rc);
}

/* VOUT_CREATE (or join the existing output) and take a reference; reply in *vr */
static int vout_ref(struct plh_conn *c, struct plh_vout_create_reply *vr, uint32_t w, uint32_t h)
{
    for (;;) {                                    /* a pending destroy is cancelled by the user count */
        glock();
        if (!g_destroying) { g_vout_users++; LeaveCriticalSection(&g_lock); break; }
        LeaveCriticalSection(&g_lock);
        Sleep(10);                                /* let an in-flight VOUT_DESTROY finish first */
    }
    struct plh_vout_create rq = { w, h, 0, 0 };
    uint32_t n = 0;
    int r = plh_conn_request(c, PLH_MSG_VOUT_CREATE, &rq, sizeof rq, vr, sizeof *vr, &n, 15000);
    if (!r && n < sizeof *vr) r = PLH_E_PROTO;
    if (r) {
        plog("VOUT_CREATE failed (%d)", r);
        glock();
        if (g_vout_users > 0) g_vout_users--;
        if (g_vout_users == 0 && g_grace_armed && g_grace_evt) SetEvent(g_grace_evt);
        LeaveCriticalSection(&g_lock);
    }
    return r;
}

static HRESULT do_duplicate(IDXGIOutput *out, IUnknown *device, const char *variant, IDXGIOutputDuplication **pdup)
{
    if (!out || !device || !pdup) return E_INVALIDARG;
    *pdup = NULL;
    struct conn_ref *cr = bridge();
    if (!cr) return DXGI_ERROR_UNSUPPORTED;
    struct plh_conn *c = cr->c;
    ID3D11Device *dev = NULL;
    if (FAILED(IUnknown_QueryInterface(device, &IID_ID3D11Device, (void **)&dev))) {
        plog("%s: the device is not an ID3D11Device", variant);
        conn_ref_put(cr);
        return DXGI_ERROR_UNSUPPORTED;
    }
    uint8_t lbuf[sizeof(struct plh_cap_output_list) + 16 * sizeof(struct plh_cap_output)];
    uint32_t ll = 0;
    if (plh_conn_request(c, PLH_MSG_CAP_LIST_OUTPUTS, NULL, 0, lbuf, sizeof lbuf, &ll, 5000) ||
        ll < sizeof(struct plh_cap_output_list)) {
        ID3D11Device_Release(dev);
        conn_ref_put(cr);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const struct plh_cap_output_list *lst = (const void *)lbuf;
    if (lst->count > 16 || ll < sizeof(*lst) + (size_t)lst->count * sizeof(struct plh_cap_output)) {
        plog("%s: malformed CAP_LIST_OUTPUTS reply (len=%u count=%u)", variant, ll, lst->count);
        ID3D11Device_Release(dev);
        conn_ref_put(cr);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const struct plh_cap_output *bo = (const void *)(lbuf + sizeof *lst);
    int which = -1, virt = 0, f2 = 0;
    struct plh_redirect f2_redir;
    memset(&f2_redir, 0, sizeof f2_redir);
    struct plh_cap_output phout;
    if (is_placeholder(out)) {                    /* the "Virtual display" entry: create the KWin output */
        struct plh_vout_create_reply vr;
        if (vout_ref(c, &vr, 0, 0)) { ID3D11Device_Release(dev); conn_ref_put(cr); return DXGI_ERROR_UNSUPPORTED; }
        memset(&phout, 0, sizeof phout);
        phout.output_id = vr.output_id; phout.x = vr.x; phout.y = vr.y; phout.width = vr.width; phout.height = vr.height;
        phout.refresh_mhz = vr.refresh_mhz; phout.flags = PLH_CAP_OUTPUT_VIRTUAL;
        snprintf(phout.name, sizeof phout.name, "%s", vr.name);
        virt = 1; which = 0;
        bo = &phout;
    } else if (f2_wanted(c)) {                    /* F2: every real screen is off -> show the virtual one instead */
        DXGI_OUTPUT_DESC od;
        uint32_t fw = 0, fh = 0;
        int have_desc = SUCCEEDED(IDXGIOutput_GetDesc(out, &od));
        if (have_desc) {
            fw = (uint32_t)(od.DesktopCoordinates.right - od.DesktopCoordinates.left);
            fh = (uint32_t)(od.DesktopCoordinates.bottom - od.DesktopCoordinates.top);
        } else {
            memset(&od, 0, sizeof od);
        }
        struct plh_vout_create_reply vr;
        if (vout_ref(c, &vr, fw, fh)) { ID3D11Device_Release(dev); conn_ref_put(cr); return DXGI_ERROR_UNSUPPORTED; }
        memset(&phout, 0, sizeof phout);
        phout.output_id = vr.output_id; phout.x = vr.x; phout.y = vr.y; phout.width = vr.width; phout.height = vr.height;
        phout.refresh_mhz = vr.refresh_mhz; phout.flags = PLH_CAP_OUTPUT_VIRTUAL;
        snprintf(phout.name, sizeof phout.name, "%s", vr.name);
        virt = 1; which = 0; bo = &phout;
        if (have_desc) {
            f2 = 1;
            f2_redir.from = (struct plh_rect){ od.DesktopCoordinates.left, od.DesktopCoordinates.top,
                                               od.DesktopCoordinates.right, od.DesktopCoordinates.bottom };
            f2_redir.to = (struct plh_rect){ vr.x, vr.y, vr.x + (int32_t)vr.width, vr.y + (int32_t)vr.height };
            plog("F2: real screens off, %s duplicates the virtual output; input redirect Windows %ld,%ld,%ld,%ld -> KWin %d,%d,%d,%d",
                 variant, (long)f2_redir.from.left, (long)f2_redir.from.top, (long)f2_redir.from.right, (long)f2_redir.from.bottom,
                 f2_redir.to.left, f2_redir.to.top, f2_redir.to.right, f2_redir.to.bottom);
        } else {
            plog("F2: real screens off, %s duplicates the virtual output (GetDesc failed, no input redirect)", variant);
        }
    } else if (!lst->count || !match_output(out, bo, (int)lst->count, &which, NULL, NULL)) {
        plog("%s: no bridge output matches", variant);
        ID3D11Device_Release(dev);
        conn_ref_put(cr);
        return DXGI_ERROR_UNSUPPORTED;
    } else if (bo[which].flags & PLH_CAP_OUTPUT_VIRTUAL) {   /* Wine now lists the real virtual output */
        struct plh_vout_create_reply vr;
        if (vout_ref(c, &vr, 0, 0)) { ID3D11Device_Release(dev); conn_ref_put(cr); return DXGI_ERROR_UNSUPPORTED; }
        virt = 1;
    }
    struct dup *d = calloc(1, sizeof *d);
    if (!d) { if (virt) vout_unref(); ID3D11Device_Release(dev); conn_ref_put(cr); return E_OUTOFMEMORY; }
    d->conn = cr;
    d->virt = virt; d->redirect = f2; d->redir = f2_redir;
    d->iface.lpVtbl = (IDXGIOutputDuplicationVtbl *)&g_dvtbl; d->ref = 1; d->dev = dev;
    InitializeCriticalSection(&d->cs); InitializeConditionVariable(&d->cv);
    struct plh_cap_open op = { bo[which].output_id, PLH_CAP_BACKEND_AUTO, PLH_CAP_F_CURSOR_METADATA, 0, 4, PLH_FMT_BGRA8 };
    uint32_t rl = 0;
    int r = plh_conn_request(c, PLH_MSG_CAP_OPEN, &op, sizeof op, &d->rep, sizeof d->rep, &rl, 120000);
    /* The virtual output was just created by VOUT_CREATE: the bridge's output list may not contain it yet
     * (PLH_E_NOENT = "unknown output"). Wait for it to settle instead of failing the first DuplicateOutput. */
    for (int tries = 0; virt && r == PLH_E_NOENT && tries < 40; tries++) {
        Sleep(100);
        r = plh_conn_request(c, PLH_MSG_CAP_OPEN, &op, sizeof op, &d->rep, sizeof d->rep, &rl, 120000);
        if (r != PLH_E_NOENT) plog("%s: CAP_OPEN of the new virtual output succeeded after %d retries", variant, tries + 1);
    }
    if (r && r != PLH_E_AGAIN) { plog("%s: CAP_OPEN error %d", variant, r); goto fail; }
    if (rl < sizeof d->rep || d->rep.slot_count == 0 || d->rep.slot_count > PLH_CAP_MAX_SLOTS ||
        d->rep.width == 0 || d->rep.height == 0 || d->rep.stride < d->rep.width * 4 ||
        (uint64_t)d->rep.stride * d->rep.height > d->rep.slot_size ||
        d->rep.slot_offset > d->rep.shm_size ||
        (uint64_t)d->rep.slot_count * d->rep.slot_size > d->rep.shm_size - d->rep.slot_offset ||
        d->rep.cursor_offset > d->rep.shm_size ||
        2ull * d->rep.cursor_size > d->rep.shm_size - d->rep.cursor_offset) {
        plog("%s: invalid CAP_OPEN geometry/SHM layout", variant);
        goto fail_close;
    }
    if (plh_shm_map(&d->shm, d->rep.shm_name, d->rep.shm_size)) { plog("%s: shm %s", variant, d->rep.shm_name); goto fail_close; }
    ID3D11Device_GetImmediateContext(dev, &d->ctx);
    if (SUCCEEDED(ID3D11DeviceContext_QueryInterface(d->ctx, &IID_ID3D10Multithread, (void **)&d->mt)))
        ID3D10Multithread_SetMultithreadProtected(d->mt, TRUE);   /* native D3D11 default */
    D3D11_TEXTURE2D_DESC td = { d->rep.width, d->rep.height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 },
                                D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    HRESULT hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &d->tex);
    if (FAILED(hr)) { plog("%s: CreateTexture2D 0x%08lx", variant, hr); goto fail_close; }
    plh_trace_install(dev, d->ctx, d->tex);
    d->desc.ModeDesc = (DXGI_MODE_DESC){ d->rep.width, d->rep.height, { bo[which].refresh_mhz ? bo[which].refresh_mhz : 60000, 1000 },
                                         DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED };
    d->desc.Rotation = DXGI_MODE_ROTATION_IDENTITY;
    d->desc.DesktopImageInSystemMemory = FALSE;
    glock();
    int slot = -1;
    for (int i = 0; i < MAXDUP; i++) if (!g_dups[i]) { slot = i; break; }
    if (slot >= 0) g_dups[slot] = d;
    LeaveCriticalSection(&g_lock);
    if (slot < 0) { plog("%s: too many duplications", variant); goto fail_close; }
    if (d->redirect) redirect_sync(cr);
    d->t_open = GetTickCount64(); d->open_tid = GetCurrentThreadId(); d->out_obj = (void *)out;
    snprintf(d->out_name, sizeof d->out_name, "%s%s", bo[which].name, is_placeholder(out) ? " via placeholder" : "");
    dlog("%s: IDXGIOutput %p%s virt=%d f2=%d bridge output id %u", variant, (void *)out, is_placeholder(out) ? " PLACEHOLDER" : "", virt, f2, bo[which].output_id);
    plog("%s OK: output %s stream %u %ux%u shm %s (device %p)", variant, bo[which].name, d->rep.stream_id, d->rep.width, d->rep.height, d->rep.shm_name, (void *)dev);
    *pdup = &d->iface;
    return S_OK;
fail_close:
    { struct plh_cap_stream_ref sr = { d->rep.stream_id, 0 }; plh_conn_request(c, PLH_MSG_CAP_CLOSE, &sr, sizeof sr, NULL, 0, NULL, 2000); }
fail:
    plh_shm_unmap(&d->shm);
    if (d->tex) ID3D11Texture2D_Release(d->tex);
    if (d->mt) ID3D10Multithread_Release(d->mt);
    if (d->ctx) ID3D11DeviceContext_Release(d->ctx);
    ID3D11Device_Release(dev);
    conn_ref_put(cr);
    if (d->virt) vout_unref();
    DeleteCriticalSection(&d->cs); free(d);
    return DXGI_ERROR_UNSUPPORTED;
}

/* ---------- DXVK output vtable ---------- */
typedef HRESULT (STDMETHODCALLTYPE *dup_fn)(IDXGIOutput1 *, IUnknown *, IDXGIOutputDuplication **);
typedef HRESULT (STDMETHODCALLTYPE *dup1_fn)(IDXGIOutput5 *, IUnknown *, UINT, UINT, const DXGI_FORMAT *, IDXGIOutputDuplication **);
static dup_fn g_orig_dup;
static dup1_fn g_orig_dup1;

static HRESULT STDMETHODCALLTYPE my_DuplicateOutput(IDXGIOutput1 *s, IUnknown *dev, IDXGIOutputDuplication **o)
{
    plog("IDXGIOutput1::DuplicateOutput(device=%p)", (void *)dev);
    HRESULT hr = do_duplicate((IDXGIOutput *)s, dev, "DuplicateOutput", o);
    plog("DuplicateOutput -> 0x%08lx", hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE my_DuplicateOutput1(IDXGIOutput5 *s, IUnknown *dev, UINT flags, UINT n, const DXGI_FORMAT *f, IDXGIOutputDuplication **o)
{
    char b[200] = ""; size_t k = 0;
    for (UINT i = 0; i < n && f && k < sizeof b - 12; i++) k += (size_t)snprintf(b + k, sizeof b - k, " %u", (unsigned)f[i]);
    plog("IDXGIOutput5::DuplicateOutput1(device=%p flags=0x%x formats=%u:%s)", (void *)dev, flags, n, b);
    int ok = 0;
    for (UINT i = 0; i < n && f; i++) if (f[i] == DXGI_FORMAT_B8G8R8A8_UNORM) ok = 1;
    if (!ok) { plog("DuplicateOutput1: BGRA8 not requested -> DXGI_ERROR_UNSUPPORTED"); return DXGI_ERROR_UNSUPPORTED; }
    HRESULT hr = do_duplicate((IDXGIOutput *)s, dev, "DuplicateOutput1", o);
    plog("DuplicateOutput1 -> 0x%08lx", hr);
    return hr;
}

static INIT_ONCE g_patch_once = INIT_ONCE_STATIC_INIT;
static void patch_slot(void **vt, size_t idx, void *fn, void **orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[idx], sizeof(void *), PAGE_READWRITE, &old)) { plog("VirtualProtect failed"); return; }
    if (orig) *orig = vt[idx];
    InterlockedExchangePointer(&vt[idx], fn);
    VirtualProtect(&vt[idx], sizeof(void *), old, &old);
}
static BOOL CALLBACK install_patch_once(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)ctx;
    IUnknown *factory = (IUnknown *)param;
    IDXGIFactory *f = NULL; IDXGIAdapter *a = NULL; IDXGIOutput *o = NULL; IDXGIOutput1 *o1 = NULL;
    if (FAILED(IUnknown_QueryInterface(factory, &IID_IDXGIFactory, (void **)&f))) return FALSE;
    BOOL ok = FALSE;
    if (SUCCEEDED(IDXGIFactory_EnumAdapters(f, 0, &a)) && SUCCEEDED(IDXGIAdapter_EnumOutputs(a, 0, &o)) &&
        SUCCEEDED(IDXGIOutput_QueryInterface(o, &IID_IDXGIOutput1, (void **)&o1))) {
        HMODULE self = NULL;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           (LPCWSTR)&install_patch, &self);
        void **vt = *(void ***)o1;
        size_t i1 = offsetof(IDXGIOutput1Vtbl, DuplicateOutput) / sizeof(void *);
        patch_slot(vt, i1, (void *)my_DuplicateOutput, (void **)&g_orig_dup);
        IDXGIOutput5 *o5 = NULL;
        if (SUCCEEDED(IDXGIOutput1_QueryInterface(o1, &IID_IDXGIOutput5, (void **)&o5))) {
            void **vt5 = *(void ***)o5;
            size_t i5 = offsetof(IDXGIOutput5Vtbl, DuplicateOutput1) / sizeof(void *);
            patch_slot(vt5, i5, (void *)my_DuplicateOutput1, (void **)&g_orig_dup1);
            IDXGIOutput5_Release(o5);
        }
        patch_slot(vt, offsetof(IDXGIOutputVtbl, GetDesc) / sizeof(void *), (void *)my_GetDesc, (void **)&g_orig_getdesc);
        IDXGIOutput6 *o6 = NULL;
        if (SUCCEEDED(IDXGIOutput1_QueryInterface(o1, &IID_IDXGIOutput6, (void **)&o6))) {
            void **vt6 = *(void ***)o6;
            patch_slot(vt6, offsetof(IDXGIOutput6Vtbl, GetDesc1) / sizeof(void *), (void *)my_GetDesc1, (void **)&g_orig_getdesc1);
            IDXGIOutput6_Release(o6);
        }
        DXGI_ADAPTER_DESC adesc;
        if (SUCCEEDED(IDXGIAdapter_GetDesc(a, &adesc))) {
            g_adapter_luid = adesc.AdapterLuid;
            g_have_luid = 1;
        }
        IDXGIAdapter_AddRef(a);
        InterlockedExchangePointer((PVOID *)&g_adapter, a);
        void **avt = *(void ***)a;
        patch_slot(avt, offsetof(IDXGIAdapterVtbl, EnumOutputs) / sizeof(void *), (void *)my_EnumOutputs, (void **)&g_orig_enumout);
        plog("DXVK output vtable patched (Output1%s) + GetDesc/GetDesc1 + Adapter::EnumOutputs", g_orig_dup1 ? " + Output5" : "");
        glock();
        if (!g_vd_evt) g_vd_evt = CreateEventW(NULL, FALSE, FALSE, NULL);
        LeaveCriticalSection(&g_lock);
        vd_refresh();
        glock();
        int have_conn = (g_cref != NULL);
        LeaveCriticalSection(&g_lock);
        if (have_conn && InterlockedCompareExchange(&g_watch_started, 1, 0) == 0) {
            HANDLE th = CreateThread(NULL, 0, vd_watcher, NULL, 0, NULL);
            if (th) CloseHandle(th);
        }
        ok = TRUE;
        IDXGIOutput1_Release(o1);
    }
    if (o) IDXGIOutput_Release(o);
    if (a) IDXGIAdapter_Release(a);
    IDXGIFactory_Release(f);
    return ok;
}
static void install_patch(IUnknown *factory)
{
    if (!factory) return;
    InitOnceExecuteOnce(&g_patch_once, install_patch_once, factory, NULL);
}

/* ---------- exports ---------- */
HRESULT WINAPI plh_CreateDXGIFactory(REFIID riid, void **pp)
{
    pf_cf fn = (pf_cf)(void *)real("CreateDXGIFactory");
    if (!fn) return E_FAIL;
    HRESULT hr = fn(riid, pp);
    if (SUCCEEDED(hr)) install_patch(*(IUnknown **)pp);
    return hr;
}
HRESULT WINAPI plh_CreateDXGIFactory1(REFIID riid, void **pp)
{
    pf_cf fn = (pf_cf)(void *)real("CreateDXGIFactory1");
    if (!fn) return E_FAIL;
    HRESULT hr = fn(riid, pp);
    if (SUCCEEDED(hr)) install_patch(*(IUnknown **)pp);
    return hr;
}
HRESULT WINAPI plh_CreateDXGIFactory2(UINT flags, REFIID riid, void **pp)
{
    pf_cf2 fn = (pf_cf2)(void *)real("CreateDXGIFactory2");
    if (!fn) return E_FAIL;
    HRESULT hr = fn(flags, riid, pp);
    if (SUCCEEDED(hr)) install_patch(*(IUnknown **)pp);
    return hr;
}
HRESULT WINAPI plh_DXGIDeclareAdapterRemovalSupport(void)
{
    pf_v fn = (pf_v)(void *)real("DXGIDeclareAdapterRemovalSupport");
    return fn ? fn() : E_FAIL;
}
HRESULT WINAPI plh_DXGIGetDebugInterface1(UINT flags, REFIID riid, void **pp)
{
    pf_dbg fn = (pf_dbg)(void *)real("DXGIGetDebugInterface1");
    return fn ? fn(flags, riid, pp) : E_FAIL;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void *r) { (void)h; (void)reason; (void)r; return TRUE; }
