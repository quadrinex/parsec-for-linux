/*
 * plh-clipsync.exe — Windows clipboard gateway for parsec-for-linux.
 *
 * Modes:
 *  1. Bridge mode (default, or `--bridge`, optional `--seconds N`):
 *     Event-driven sync via AddClipboardFormatListener (WM_CLIPBOARDUPDATE) and
 *     plh-bridge service 0x05 (UTF-8 text, PNG, CF_DIB). Built when PLH_CLIP_BRIDGE is defined.
 *  2. Legacy directory mode (`<Unix directory> [--seconds N]`):
 *     File-based UTF-8 text gateway paired with plh-clipd.sh (kept for backwards compatibility
 *     and standalone compilation in tests/t41-clipboard.sh).
 */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef PLH_CLIP_BRIDGE
#include "client/plh_client.h"
#endif

#define PLH_CLIP_LEGACY_MAX (16u << 20)

/* ================================================================== legacy directory mode */
static char LEGACY_DIR[MAX_PATH];

static char *legacy_readfile(const char *p)
{
    HANDLE h = CreateFileA(p, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    DWORD hi = 0;
    DWORD n = GetFileSize(h, &hi);
    if (n == INVALID_FILE_SIZE || hi != 0 || n > PLH_CLIP_LEGACY_MAX) {
        CloseHandle(h);
        return NULL;
    }
    char *b = malloc((size_t)n + 1);
    if (!b) {
        CloseHandle(h);
        return NULL;
    }
    size_t off = 0;
    while (off < (size_t)n) {
        DWORD r = 0;
        if (!ReadFile(h, b + off, (DWORD)((size_t)n - off), &r, NULL)) {
            CloseHandle(h);
            free(b);
            return NULL;
        }
        if (r == 0) break;
        off += r;
    }
    b[off] = '\0';
    CloseHandle(h);
    return b;
}

static void legacy_writefile(const char *name, const char *data)
{
    char tmp[MAX_PATH], dst[MAX_PATH];
    int tl = snprintf(tmp, sizeof tmp, "%s%s.tmp", LEGACY_DIR, name);
    int dl = snprintf(dst, sizeof dst, "%s%s", LEGACY_DIR, name);
    if (tl < 0 || (size_t)tl >= sizeof tmp || dl < 0 || (size_t)dl >= sizeof dst) return;
    size_t len = strlen(data);
    if (len > PLH_CLIP_LEGACY_MAX) return;
    HANDLE h = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    size_t off = 0;
    BOOL ok = TRUE;
    while (off < len) {
        DWORD w = 0;
        if (!WriteFile(h, data + off, (DWORD)(len - off), &w, NULL) || w == 0) {
            ok = FALSE;
            break;
        }
        off += w;
    }
    CloseHandle(h);
    if (!ok || !MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmp);
    }
}

static BOOL legacy_set_text(const char *u8)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, u8, -1, NULL, 0);
    if (n <= 0 || (size_t)n > PLH_CLIP_LEGACY_MAX) return FALSE;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (size_t)n * sizeof(WCHAR));
    if (!g) return FALSE;
    WCHAR *dst = GlobalLock(g);
    if (!dst) {
        GlobalFree(g);
        return FALSE;
    }
    int r = MultiByteToWideChar(CP_UTF8, 0, u8, -1, dst, n);
    GlobalUnlock(g);
    if (r <= 0) {
        GlobalFree(g);
        return FALSE;
    }
    if (!OpenClipboard(NULL)) {
        GlobalFree(g);
        return FALSE;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, g)) {
        CloseClipboard();
        GlobalFree(g);
        return FALSE;
    }
    CloseClipboard();
    return TRUE;
}

static char *legacy_get_text(BOOL *opened)
{
    char *out = NULL;
    *opened = FALSE;
    if (!OpenClipboard(NULL)) return NULL;
    *opened = TRUE;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        WCHAR *w = GlobalLock(h);
        if (w) {
            int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
            if (n > 0 && (size_t)n <= PLH_CLIP_LEGACY_MAX) {
                out = malloc((size_t)n);
                if (out && WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL) <= 0) {
                    free(out);
                    out = NULL;
                }
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return out;
}

static int run_legacy_mode(const char *unix_dir, long once)
{
    int dl = snprintf(LEGACY_DIR, sizeof LEGACY_DIR, "Z:%s/", unix_dir);
    if (dl < 0 || (size_t)dl >= sizeof LEGACY_DIR) return 1;
    for (char *c = LEGACY_DIR; *c; c++) if (*c == '/') *c = '\\';
    char lp[MAX_PATH], rp[MAX_PATH];
    int lpl = snprintf(lp, sizeof lp, "%slinux.txt", LEGACY_DIR);
    int rpl = snprintf(rp, sizeof rp, "%slinux.reading", LEGACY_DIR);
    if (lpl < 0 || (size_t)lpl >= sizeof lp || rpl < 0 || (size_t)rpl >= sizeof rp) return 1;

    DWORD seq = GetClipboardSequenceNumber();
    unsigned long long ticks = 0;
    for (;;) {
        if (MoveFileExA(lp, rp, MOVEFILE_REPLACE_EXISTING) ||
            GetFileAttributesA(rp) != INVALID_FILE_ATTRIBUTES) {
            char *l = legacy_readfile(rp);
            if (l) {
                if (legacy_set_text(l)) {
                    seq = GetClipboardSequenceNumber();
                    DeleteFileA(rp);
                }
                free(l);
            } else {
                DeleteFileA(rp);
            }
        }
        DWORD s = GetClipboardSequenceNumber();
        if (s != seq) {
            BOOL opened = FALSE;
            char *t = legacy_get_text(&opened);
            if (opened) {
                seq = s;
                if (t) {
                    legacy_writefile("windows.txt", t);
                    free(t);
                }
            }
        }
        Sleep(150);
        ticks += 150;
        if (once > 0 && ticks >= (unsigned long long)once * 1000ull) break;
    }
    return 0;
}

/* ================================================================== bridge mode */
#ifdef PLH_CLIP_BRIDGE

#define WM_CLIP_REMOTE       (WM_APP + 1)
#define WM_CLIP_DISCONNECTED (WM_APP + 2)

#define TIMER_RECONNECT      1
#define TIMER_EXIT           2
#define TIMER_FALLBACK_POLL  3

#define RECONNECT_MS         2000u

struct clip_fp {
    BOOL     valid;
    uint32_t format;
    uint32_t size;
    uint64_t hash;
};

struct remote_slot {
    BOOL     valid;
    uint32_t format;
    uint32_t size;
    uint8_t *data;
};

static HWND             g_hwnd;
static UINT             g_cf_png;
static BOOL             g_listener_ok;
static struct plh_conn *g_conn;
static uintptr_t        g_conn_gen;
static uint32_t         g_send_seq;

static CRITICAL_SECTION g_cs;
static struct remote_slot g_pending;

static struct clip_fp   g_last_fp;
static BOOL             g_have_own_seq;
static DWORD            g_own_seq;
static DWORD            g_fallback_seq;

static uint64_t clip_hash(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static struct clip_fp make_fp(uint32_t format, const void *data, uint32_t size)
{
    struct clip_fp fp;
    fp.valid = TRUE;
    fp.format = format;
    fp.size = size;
    fp.hash = clip_hash(data, size);
    return fp;
}

static BOOL fp_equal(const struct clip_fp *a, const struct clip_fp *b)
{
    return a->valid && b->valid &&
           a->format == b->format &&
           a->size == b->size &&
           a->hash == b->hash;
}

static BOOL open_clipboard_retry(HWND hwnd)
{
    for (int i = 0; i < 5; i++) {
        if (OpenClipboard(hwnd))
            return TRUE;
        Sleep(10);
    }
    return FALSE;
}

static void on_bridge_event(void *user, const struct plh_msg_hdr *h, const void *payload)
{
    uintptr_t gen = (uintptr_t)user;
    if (h->type == PLH_MSG_BYE) {
        if (g_hwnd)
            PostMessageA(g_hwnd, WM_CLIP_DISCONNECTED, (WPARAM)gen, 0);
        return;
    }
    if (h->type != PLH_MSG_CLIP_EVENT)
        return;
    if (h->size < sizeof(struct plh_clip_hdr))
        return;

    struct plh_clip_hdr ch;
    memcpy(&ch, payload, sizeof ch);
    if (ch.size > PLH_CLIP_MAX_DATA || sizeof ch + ch.size > h->size)
        return;

    uint8_t *buf = malloc(ch.size ? ch.size : 1u);
    if (!buf)
        return;
    if (ch.size > 0)
        memcpy(buf, (const uint8_t *)payload + sizeof ch, ch.size);

    EnterCriticalSection(&g_cs);
    free(g_pending.data);
    g_pending.data = buf;
    g_pending.size = ch.size;
    g_pending.format = ch.format;
    g_pending.valid = TRUE;
    LeaveCriticalSection(&g_cs);

    if (g_hwnd)
        PostMessageA(g_hwnd, WM_CLIP_REMOTE, 0, 0);
}

static void bridge_disconnect(void)
{
    if (g_conn) {
        plh_conn_close(g_conn);
        g_conn = NULL;
    }
}

static BOOL bridge_try_connect(void)
{
    if (g_conn)
        return TRUE;

    struct plh_hello_reply rep;
    memset(&rep, 0, sizeof rep);
    struct plh_conn *c = NULL;
    int r = plh_conn_open(&c, PLH_CLIENT_CLIPBOARD, "plh-clipsync.exe", &rep);
    if (r != PLH_OK)
        return FALSE;

    if (!(rep.services & (1u << PLH_SVC_CLIPBOARD))) {
        plh_conn_close(c);
        return FALSE;
    }

    uintptr_t gen = ++g_conn_gen;
    plh_conn_set_event_cb(c, on_bridge_event, (void *)gen);
    if (plh_conn_start_reader(c) != PLH_OK) {
        plh_conn_close(c);
        return FALSE;
    }

    r = plh_conn_request(c, PLH_MSG_CLIP_SUBSCRIBE, NULL, 0, NULL, 0, NULL, 5000);
    if (r != PLH_OK) {
        plh_conn_close(c);
        return FALSE;
    }

    g_conn = c;
    KillTimer(g_hwnd, TIMER_RECONNECT);
    return TRUE;
}

static int clip_images_enabled(void)
{
    const char *v = getenv("PLH_CLIP_IMAGES");
    return !v || strcmp(v, "0") != 0;
}

static BOOL apply_remote_clipboard(HWND hwnd, uint32_t fmt, const uint8_t *data, uint32_t size)
{
    UINT win_fmt = 0;
    HGLOBAL g = NULL;

    if (fmt == PLH_CLIP_FMT_TEXT) {
        win_fmt = CF_UNICODETEXT;
        if (size == 0) {
            g = GlobalAlloc(GMEM_MOVEABLE, sizeof(WCHAR));
            if (!g) return FALSE;
            WCHAR *dst = GlobalLock(g);
            if (!dst) { GlobalFree(g); return FALSE; }
            dst[0] = L'\0';
            GlobalUnlock(g);
        } else {
            int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)data, (int)size, NULL, 0);
            if (n <= 0) return FALSE;
            g = GlobalAlloc(GMEM_MOVEABLE, ((size_t)n + 1u) * sizeof(WCHAR));
            if (!g) return FALSE;
            WCHAR *dst = GlobalLock(g);
            if (!dst) { GlobalFree(g); return FALSE; }
            int r = MultiByteToWideChar(CP_UTF8, 0, (const char *)data, (int)size, dst, n);
            dst[n] = L'\0';
            GlobalUnlock(g);
            if (r <= 0) { GlobalFree(g); return FALSE; }
        }
    } else if (fmt == PLH_CLIP_FMT_PNG) {
        if (!clip_images_enabled()) return FALSE;
        if (!g_cf_png || size < 8u) return FALSE;
        win_fmt = g_cf_png;
        g = GlobalAlloc(GMEM_MOVEABLE, size);
        if (!g) return FALSE;
        void *dst = GlobalLock(g);
        if (!dst) { GlobalFree(g); return FALSE; }
        memcpy(dst, data, size);
        GlobalUnlock(g);
    } else if (fmt == PLH_CLIP_FMT_DIB) {
        if (!clip_images_enabled()) return FALSE;
        if (size < 12u) return FALSE;
        win_fmt = CF_DIB;
        g = GlobalAlloc(GMEM_MOVEABLE, size);
        if (!g) return FALSE;
        void *dst = GlobalLock(g);
        if (!dst) { GlobalFree(g); return FALSE; }
        memcpy(dst, data, size);
        GlobalUnlock(g);
    } else {
        return FALSE;
    }

    if (!open_clipboard_retry(hwnd)) {
        GlobalFree(g);
        return FALSE;
    }
    EmptyClipboard();
    if (!SetClipboardData(win_fmt, g)) {
        CloseClipboard();
        GlobalFree(g);
        return FALSE;
    }
    CloseClipboard();

    g_own_seq = GetClipboardSequenceNumber();
    g_have_own_seq = TRUE;
    g_fallback_seq = g_own_seq;
    return TRUE;
}

static void handle_local_clipboard_change(HWND hwnd)
{
    DWORD seq = GetClipboardSequenceNumber();
    if (g_have_own_seq && seq == g_own_seq)
        return;
    if (!g_conn)
        return;

    if (!open_clipboard_retry(hwnd))
        return;

    uint32_t fmt = 0;
    uint32_t payload_len = 0;
    uint8_t *msg = NULL;

    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            WCHAR *w = GlobalLock(h);
            if (w) {
                int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
                if (n > 0) {
                    uint32_t u8_len = (uint32_t)(n - 1); /* exclude trailing NUL */
                    if (u8_len <= PLH_CLIP_MAX_DATA) {
                        msg = malloc(sizeof(struct plh_clip_hdr) + (size_t)n);
                        if (msg) {
                            int r = WideCharToMultiByte(CP_UTF8, 0, w, -1,
                                                        (char *)(msg + sizeof(struct plh_clip_hdr)),
                                                        n, NULL, NULL);
                            if (r > 0) {
                                fmt = PLH_CLIP_FMT_TEXT;
                                payload_len = u8_len;
                            } else {
                                free(msg);
                                msg = NULL;
                            }
                        }
                    }
                }
                GlobalUnlock(h);
            }
        }
    } else if (clip_images_enabled() && g_cf_png && IsClipboardFormatAvailable(g_cf_png)) {
        HANDLE h = GetClipboardData(g_cf_png);
        if (h) {
            SIZE_T sz = GlobalSize(h);
            if (sz >= 8u && sz <= PLH_CLIP_MAX_DATA) {
                void *src = GlobalLock(h);
                if (src) {
                    msg = malloc(sizeof(struct plh_clip_hdr) + (size_t)sz);
                    if (msg) {
                        memcpy(msg + sizeof(struct plh_clip_hdr), src, (size_t)sz);
                        fmt = PLH_CLIP_FMT_PNG;
                        payload_len = (uint32_t)sz;
                    }
                    GlobalUnlock(h);
                }
            }
        }
    } else if (clip_images_enabled() && IsClipboardFormatAvailable(CF_DIB)) {
        HANDLE h = GetClipboardData(CF_DIB);
        if (h) {
            SIZE_T sz = GlobalSize(h);
            if (sz >= 12u && sz <= PLH_CLIP_MAX_DATA) {
                void *src = GlobalLock(h);
                if (src) {
                    msg = malloc(sizeof(struct plh_clip_hdr) + (size_t)sz);
                    if (msg) {
                        memcpy(msg + sizeof(struct plh_clip_hdr), src, (size_t)sz);
                        fmt = PLH_CLIP_FMT_DIB;
                        payload_len = (uint32_t)sz;
                    }
                    GlobalUnlock(h);
                }
            }
        }
    }

    CloseClipboard();

    if (!msg || fmt == 0) {
        free(msg);
        return;
    }

    const uint8_t *data = msg + sizeof(struct plh_clip_hdr);
    struct clip_fp fp = make_fp(fmt, data, payload_len);
    if (fp_equal(&fp, &g_last_fp)) {
        free(msg);
        return;
    }

    g_last_fp = fp;
    struct plh_clip_hdr ch = {
        .format = fmt,
        .size   = payload_len,
        .seq    = ++g_send_seq,
        .flags  = 0,
    };
    memcpy(msg, &ch, sizeof ch);

    int r = plh_conn_send(g_conn, PLH_MSG_CLIP_SET, msg, (uint32_t)(sizeof ch + payload_len));
    free(msg);
    if (r != PLH_OK) {
        bridge_disconnect();
        SetTimer(hwnd, TIMER_RECONNECT, RECONNECT_MS, NULL);
    }
}

static LRESULT CALLBACK clip_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLIPBOARDUPDATE:
        handle_local_clipboard_change(hwnd);
        return 0;

    case WM_CLIP_REMOTE: {
        BOOL valid = FALSE;
        uint32_t fmt = 0, size = 0;
        uint8_t *data = NULL;

        EnterCriticalSection(&g_cs);
        if (g_pending.valid) {
            valid = TRUE;
            fmt = g_pending.format;
            size = g_pending.size;
            data = g_pending.data;
            g_pending.data = NULL;
            g_pending.size = 0;
            g_pending.valid = FALSE;
        }
        LeaveCriticalSection(&g_cs);

        if (valid) {
            struct clip_fp fp = make_fp(fmt, data, size);
            if (!fp_equal(&fp, &g_last_fp)) {
                if (apply_remote_clipboard(hwnd, fmt, data, size))
                    g_last_fp = fp;
            }
            free(data);
        }
        return 0;
    }

    case WM_CLIP_DISCONNECTED:
        if ((uintptr_t)wp == g_conn_gen) {
            bridge_disconnect();
            SetTimer(hwnd, TIMER_RECONNECT, RECONNECT_MS, NULL);
        }
        return 0;

    case WM_TIMER:
        if (wp == TIMER_RECONNECT) {
            bridge_try_connect();
        } else if (wp == TIMER_EXIT) {
            KillTimer(hwnd, TIMER_EXIT);
            PostQuitMessage(0);
        } else if (wp == TIMER_FALLBACK_POLL) {
            DWORD s = GetClipboardSequenceNumber();
            if (s != g_fallback_seq) {
                g_fallback_seq = s;
                handle_local_clipboard_change(hwnd);
            }
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

static int run_bridge_mode(long seconds)
{
    InitializeCriticalSection(&g_cs);
    g_cf_png = RegisterClipboardFormatA("PNG");

    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = clip_wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "PlhClipSyncWnd";
    if (!RegisterClassA(&wc)) {
        DeleteCriticalSection(&g_cs);
        return 1;
    }

    g_hwnd = CreateWindowExA(0, wc.lpszClassName, "plh-clipsync", 0,
                             0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    if (!g_hwnd) {
        DeleteCriticalSection(&g_cs);
        return 1;
    }

    g_fallback_seq = GetClipboardSequenceNumber();
    g_listener_ok = AddClipboardFormatListener(g_hwnd);
    if (!g_listener_ok) {
        /* Fallback only if AddClipboardFormatListener is unavailable. */
        SetTimer(g_hwnd, TIMER_FALLBACK_POLL, 250u, NULL);
    }

    if (seconds > 0) {
        unsigned long long ms = (unsigned long long)seconds * 1000ull;
        if (ms > (unsigned long long)UINT_MAX)
            ms = (unsigned long long)UINT_MAX;
        SetTimer(g_hwnd, TIMER_EXIT, (UINT)ms, NULL);
    }

    if (!bridge_try_connect())
        SetTimer(g_hwnd, TIMER_RECONNECT, RECONNECT_MS, NULL);

    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }

    if (g_listener_ok) {
        RemoveClipboardFormatListener(g_hwnd);
        g_listener_ok = FALSE;
    }
    bridge_disconnect();

    if (IsWindow(g_hwnd))
        DestroyWindow(g_hwnd);
    g_hwnd = NULL;

    EnterCriticalSection(&g_cs);
    free(g_pending.data);
    g_pending.data = NULL;
    g_pending.valid = FALSE;
    LeaveCriticalSection(&g_cs);
    DeleteCriticalSection(&g_cs);
    return 0;
}
#endif /* PLH_CLIP_BRIDGE */

/* ================================================================== entry point */
static int parse_seconds(const char *s, long *out)
{
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || end == s || *end != '\0' || v < 0)
        return -1;
    *out = v;
    return 0;
}

int main(int argc, char **argv)
{
    long seconds = 0;

    /* Legacy directory mode: plh-clipsync.exe <Unix directory> [--seconds N] */
    if (argc >= 2 && argv[1][0] == '/') {
        if (argc > 2) {
            if (argc != 4 || strcmp(argv[2], "--seconds") != 0 ||
                parse_seconds(argv[3], &seconds) < 0) {
                return 1;
            }
        }
        return run_legacy_mode(argv[1], seconds);
    }

    /* Bridge mode: plh-clipsync.exe [--bridge] [--seconds N] */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bridge") == 0) {
            continue;
        } else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            if (parse_seconds(argv[++i], &seconds) < 0)
                return 1;
        } else {
            return 1;
        }
    }

#ifdef PLH_CLIP_BRIDGE
    return run_bridge_mode(seconds);
#else
    fprintf(stderr, "plh-clipsync: built without bridge support; pass a clip directory\n");
    return 1;
#endif
}
