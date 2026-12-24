/* plh-input-hook.exe — relay of input injected by Parsec (PE, dedicated prefix).
 *
 * Under Wine, SendInput / mouse_event / keybd_event (public APIs a Parsec host uses) only
 * change wineserver's input state: nothing reaches the Wayland compositor. This program
 * installs PUBLIC low-level hooks (SetWindowsHookEx WH_MOUSE_LL / WH_KEYBOARD_LL), which see
 * in the Wine desktop all input flagged INJECTED (LLMHF_INJECTED / LLKHF_INJECTED),
 * swallow it (no double delivery: the real input comes back through KWin -> XWayland -> Wine), and
 * send it to the plh-bridge daemon (service 0x03), which replays it on the real desktop.
 * No Parsec binary is modified or instrumented: observation through public Windows APIs.
 *
 * Motion: the hook only receives the final position (pt). Since events are swallowed,
 * the Wine cursor c stays fixed; we send MOVE_ABS(pt) AND an inferred MOVE_REL (pt - c, flag
 * PLH_IEV_F_INFERRED); the daemon chooses (absolute by default). Wine's acceleration of relative
 * motion (MouseSpeed/Threshold) is disabled for the session (SPI_SETMOUSE, not persistent).
 *
 * Usage: plh-input-hook.exe [--dry-run] [--passthrough] [--seconds N] [-v]
 *   --dry-run     does not open the bridge, prints the events (stdout)
 *   --passthrough does not swallow events (diagnostics)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../bridge/client/plh_client.h"

static HHOOK hm, hk;
static HWND g_layout_wnd;
static struct plh_conn *conn;
static int dry, passthrough, verbose;
static int recenter_enabled;
static int vscr_x, vscr_y, vscr_w, vscr_h;
static volatile LONG recenter_pending;
static volatile LONG recenter_in_progress;
static LONG recenter_cx, recenter_cy;
static volatile LONG sent, failed;
static volatile LONG connected;

#define EDGE_MARGIN 4
#define WM_APP_RECENTER (WM_APP + 1)

static void update_vscreen(void)
{
    vscr_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    vscr_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    vscr_w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    vscr_h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
}

#define RING_CAP 4096
static struct plh_input_ev ring[RING_CAP];
static unsigned ring_head, ring_tail, ring_count;
static int layout_pending;
static int worker_stop;
static CRITICAL_SECTION q_lock;
static HANDLE q_wake;
static int lock_init_done;

struct mons { struct plh_input_layout_hdr h; struct plh_input_monitor m[16]; };
static BOOL CALLBACK mon_cb(HMONITOR hmon, HDC dc, LPRECT r, LPARAM lp)
{
    (void)dc; (void)r;
    struct mons *ms = (struct mons *)lp;
    MONITORINFO mi; mi.cbSize = sizeof mi;
    if (ms->h.count < 16 && GetMonitorInfoW(hmon, &mi)) {
        struct plh_input_monitor *m = &ms->m[ms->h.count++];
        m->x = mi.rcMonitor.left; m->y = mi.rcMonitor.top;
        m->w = mi.rcMonitor.right - mi.rcMonitor.left; m->h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        m->primary = (mi.dwFlags & MONITORINFOF_PRIMARY) ? 1 : 0; m->reserved = 0;
    }
    return TRUE;
}

static int send_layout(void)
{
    struct mons ms;
    memset(&ms, 0, sizeof ms);
    EnumDisplayMonitors(NULL, NULL, mon_cb, (LPARAM)&ms);
    for (uint32_t i = 0; i < ms.h.count; i++)
        printf("monitor %d,%d %dx%d%s\n", ms.m[i].x, ms.m[i].y, ms.m[i].w, ms.m[i].h, ms.m[i].primary ? " primary" : "");
    if (!conn || ms.h.count == 0) {
        if (ms.h.count == 0) fprintf(stderr, "plh-input-hook: no monitors enumerated, skipping SET_LAYOUT\n");
        fflush(stdout);
        return PLH_OK;
    }
    struct plh_input_layout_reply r; uint32_t rl = 0;
    memset(&r, 0, sizeof r);
    int st = plh_conn_request(conn, PLH_MSG_INPUT_SET_LAYOUT, &ms,
                              (uint32_t)(sizeof ms.h + ms.h.count * sizeof ms.m[0]), &r, sizeof r, &rl, 3000);
    if (st == PLH_OK && rl >= sizeof r) {
        printf("layout status=%d/%d translation=%+d,%+d kwin_desktop=%d,%d %dx%d\n", st, r.status, r.tx, r.ty,
               r.desk_x, r.desk_y, r.desk_w, r.desk_h);
    } else {
        printf("layout request failed: status=%d\n", st);
    }
    fflush(stdout);
    return st;
}

static void drop_connection(const char *reason)
{
    InterlockedExchange(&connected, 0);
    if (conn) {
        plh_conn_close(conn);
        conn = NULL;
    }
    EnterCriticalSection(&q_lock);
    ring_head = ring_tail = ring_count = 0;
    LeaveCriticalSection(&q_lock);
    fprintf(stderr, "plh-input-hook: %s; passing input through\n", reason);
}

static DWORD WINAPI worker_main(LPVOID arg)
{
    (void)arg;
    for (;;) {
        struct plh_input_ev batch[64];
        unsigned n = 0;
        int do_layout = 0;
        int stop = 0;

        EnterCriticalSection(&q_lock);
        if (layout_pending) {
            do_layout = 1;
            layout_pending = 0;
        }
        while (n < 64 && ring_count > 0) {
            batch[n++] = ring[ring_head];
            ring_head = (ring_head + 1) % RING_CAP;
            ring_count--;
        }
        stop = worker_stop;
        LeaveCriticalSection(&q_lock);

        if (n == 0 && !do_layout) {
            if (stop) break;
            if (!InterlockedCompareExchange(&connected, 0, 0)) {
                WaitForSingleObject(q_wake, 1000);
                EnterCriticalSection(&q_lock);
                stop = worker_stop;
                LeaveCriticalSection(&q_lock);
                if (stop) break;
                struct plh_hello_reply hr;
                struct plh_conn *nc = NULL;
                int st = plh_conn_open(&nc, PLH_CLIENT_INPUT, "plh-input-hook", &hr);
                if (st == PLH_OK && (hr.services & (1u << PLH_SVC_INPUT))) {
                    conn = nc;
                    InterlockedExchange(&connected, 1);
                    fprintf(stderr, "plh-input-hook: reconnected to bridge\n");
                    if (send_layout() == PLH_E_IO)
                        drop_connection("bridge connection lost during layout sync");
                } else {
                    if (nc) plh_conn_close(nc);
                }
            } else {
                WaitForSingleObject(q_wake, INFINITE);
            }
            continue;
        }

        if (do_layout && conn) {
            if (send_layout() == PLH_E_IO)
                drop_connection("bridge connection lost during layout update");
        }

        if (n > 0) {
            if (verbose) {
                for (unsigned i = 0; i < n; i++)
                    printf("EV type=%u flags=0x%x code=0x%x a=%d b=%d\n",
                           batch[i].type, batch[i].flags, batch[i].code, batch[i].a, batch[i].b);
                fflush(stdout);
            }
            if (conn) {
                struct { struct plh_input_events_hdr h; struct plh_input_ev e[64]; } m;
                m.h.count = n; m.h.reserved = 0;
                memcpy(m.e, batch, sizeof(batch[0]) * n);
                int st = plh_conn_send(conn, PLH_MSG_INPUT_EVENTS, &m,
                                       (uint32_t)(sizeof m.h + sizeof(batch[0]) * n));
                if (st == PLH_OK) {
                    InterlockedExchangeAdd(&sent, (LONG)n);
                } else {
                    InterlockedExchangeAdd(&failed, (LONG)n);
                    if (st == PLH_E_IO)
                        drop_connection("bridge connection lost");
                }
            } else {
                InterlockedExchangeAdd(&failed, (LONG)n);
            }
        }
    }
    return 0;
}

static void ship(const struct plh_input_ev *ev, int n)
{
    if (dry) {
        for (int i = 0; i < n; i++)
            printf("EV type=%u flags=0x%x code=0x%x a=%d b=%d\n", ev[i].type, ev[i].flags, ev[i].code, ev[i].a, ev[i].b);
        fflush(stdout);
        return;
    }
    int dropped = 0;
    EnterCriticalSection(&q_lock);
    if (ring_count + (unsigned)n <= RING_CAP) {
        for (int i = 0; i < n; i++) {
            ring[ring_tail] = ev[i];
            ring_tail = (ring_tail + 1) % RING_CAP;
            ring_count++;
        }
    } else {
        dropped = n;
    }
    LeaveCriticalSection(&q_lock);
    if (dropped) InterlockedExchangeAdd(&failed, (LONG)dropped);
    else if (q_wake) SetEvent(q_wake);
}

static LRESULT CALLBACK mouse_ll(int code, WPARAM wp, LPARAM lp)
{
    if (code != HC_ACTION) return CallNextHookEx(hm, code, wp, lp);
    const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)lp;
    if (!(m->flags & LLMHF_INJECTED)) return CallNextHookEx(hm, code, wp, lp);
    if (!dry && !InterlockedCompareExchange(&connected, 0, 0))
        return CallNextHookEx(hm, code, wp, lp);
    struct plh_input_ev ev[2];
    memset(ev, 0, sizeof ev);
    int n = 1;
    ev[0].time_ms = m->time;
    switch (wp) {
    case WM_MOUSEMOVE: {
        /* Ignore synthetic callback generated while our own edge-recentering SetCursorPos runs. */
        if (InterlockedCompareExchange(&recenter_in_progress, 0, 0) &&
            m->pt.x == recenter_cx && m->pt.y == recenter_cy)
            return CallNextHookEx(hm, code, wp, lp);
        POINT c;
        int have_c = GetCursorPos(&c) != 0;
        ev[0].type = PLH_IEV_MOVE_ABS; ev[0].a = m->pt.x; ev[0].b = m->pt.y;
        if (have_c) {
            ev[1].type = PLH_IEV_MOVE_REL; ev[1].flags = PLH_IEV_F_INFERRED;
            ev[1].a = m->pt.x - c.x; ev[1].b = m->pt.y - c.y; ev[1].time_ms = m->time;
            n = 2;
        }
        /* Edge recentering: keep Wine's cursor away from virtual screen borders so relative
         * SendInput deltas from Parsec never clamp when turning 360 degrees in FPS games. */
        if (recenter_enabled && !passthrough && g_layout_wnd && vscr_w >= 32 && vscr_h >= 32) {
            int near_edge =
                (m->pt.x <= vscr_x + EDGE_MARGIN || m->pt.x >= vscr_x + vscr_w - 1 - EDGE_MARGIN ||
                 m->pt.y <= vscr_y + EDGE_MARGIN || m->pt.y >= vscr_y + vscr_h - 1 - EDGE_MARGIN ||
                 (have_c && (c.x <= vscr_x + EDGE_MARGIN || c.x >= vscr_x + vscr_w - 1 - EDGE_MARGIN ||
                             c.y <= vscr_y + EDGE_MARGIN || c.y >= vscr_y + vscr_h - 1 - EDGE_MARGIN)));
            if (near_edge && InterlockedCompareExchange(&recenter_pending, 1, 0) == 0)
                PostMessageW(g_layout_wnd, WM_APP_RECENTER, 0, 0);
        }
        break;
    }
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        ev[0].type = PLH_IEV_BUTTON; ev[0].code = PLH_IBTN_LEFT; ev[0].b = wp == WM_LBUTTONDOWN; break;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        ev[0].type = PLH_IEV_BUTTON; ev[0].code = PLH_IBTN_RIGHT; ev[0].b = wp == WM_RBUTTONDOWN; break;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        ev[0].type = PLH_IEV_BUTTON; ev[0].code = PLH_IBTN_MIDDLE; ev[0].b = wp == WM_MBUTTONDOWN; break;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: {
        WORD xb = HIWORD(m->mouseData);
        if (xb != XBUTTON1 && xb != XBUTTON2) return CallNextHookEx(hm, code, wp, lp);
        ev[0].type = PLH_IEV_BUTTON;
        ev[0].code = xb == XBUTTON2 ? PLH_IBTN_X2 : PLH_IBTN_X1;
        ev[0].b = wp == WM_XBUTTONDOWN;
        break;
    }
    case WM_MOUSEWHEEL:
        ev[0].type = PLH_IEV_WHEEL; ev[0].a = (short)HIWORD(m->mouseData); break;
    case WM_MOUSEHWHEEL:
        ev[0].type = PLH_IEV_WHEEL; ev[0].b = (short)HIWORD(m->mouseData); break;
    default:
        return CallNextHookEx(hm, code, wp, lp);
    }
    ship(ev, n);
    return passthrough ? CallNextHookEx(hm, code, wp, lp) : 1;
}

static LRESULT CALLBACK kbd_ll(int code, WPARAM wp, LPARAM lp)
{
    if (code != HC_ACTION) return CallNextHookEx(hk, code, wp, lp);
    const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
    if (!(k->flags & LLKHF_INJECTED)) return CallNextHookEx(hk, code, wp, lp);
    if (k->dwExtraInfo == 0x504C4849u) return CallNextHookEx(hk, code, wp, lp); /* local winctl hotkey (e.g. Parsec Ctrl+F1 approve) */
    if (!dry && !InterlockedCompareExchange(&connected, 0, 0))
        return CallNextHookEx(hk, code, wp, lp);
    struct plh_input_ev ev;
    memset(&ev, 0, sizeof ev);
    ev.type = PLH_IEV_KEY;
    ev.code = (uint16_t)k->scanCode;      /* 0 if the caller only gave the VK */
    ev.a = (int32_t)k->vkCode;
    ev.b = !(k->flags & LLKHF_UP);
    ev.flags = (k->flags & LLKHF_EXTENDED) ? PLH_IEV_F_EXTENDED : 0;
    ev.time_ms = k->time;
    ship(&ev, 1);
    return passthrough ? CallNextHookEx(hk, code, wp, lp) : 1;
}

/* Screens moved or (un)plugged: resend once the burst of changes is over. */
#define LAYOUT_TIMER 2
#define LAYOUT_DELAY_MS 500

static LRESULT CALLBACK layout_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_APP_RECENTER) {
        InterlockedExchange(&recenter_pending, 0);
        if (vscr_w >= 32 && vscr_h >= 32) {
            LONG cx = vscr_x + vscr_w / 2;
            LONG cy = vscr_y + vscr_h / 2;
            recenter_cx = cx;
            recenter_cy = cy;
            InterlockedExchange(&recenter_in_progress, 1);
            SetCursorPos((int)cx, (int)cy);
            InterlockedExchange(&recenter_in_progress, 0);
        }
        return 0;
    }
    if (m == WM_DISPLAYCHANGE) {
        update_vscreen();
        SetTimer(w, LAYOUT_TIMER, LAYOUT_DELAY_MS, NULL);
        return 0;
    }
    if (m == WM_TIMER && wp == LAYOUT_TIMER) {
        KillTimer(w, LAYOUT_TIMER);
        if (dry) {
            send_layout();
        } else {
            EnterCriticalSection(&q_lock);
            layout_pending = 1;
            LeaveCriticalSection(&q_lock);
            if (q_wake) SetEvent(q_wake);
        }
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

int main(int argc, char **argv)
{
    int secs = 0, rc = 1;
    int orig_acc[3] = { 0, 0, 0 };
    int have_orig_acc = 0;
    HANDLE worker_th = NULL;
    HWND lw = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dry-run")) dry = 1;
        else if (!strcmp(argv[i], "--passthrough")) passthrough = 1;
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) secs = atoi(argv[++i]);
        else { fprintf(stderr, "usage: plh-input-hook.exe [--dry-run] [--passthrough] [--seconds N] [-v]\n"); return 2; }
    }
    if (!dry) {
        struct plh_hello_reply hr;
        int st = plh_conn_open(&conn, PLH_CLIENT_INPUT, "plh-input-hook", &hr);
        if (st != PLH_OK) { fprintf(stderr, "plh-input-hook: bridge unavailable (%d)\n", st); return 1; }
        if (!(hr.services & (1u << PLH_SVC_INPUT))) {
            fprintf(stderr, "plh-input-hook: input service missing from the bridge\n");
            plh_conn_close(conn);
            conn = NULL;
            return 1;
        }
        InterlockedExchange(&connected, 1);
    }
    if (send_layout() == PLH_E_IO && !dry) {
        InterlockedExchange(&connected, 0);
        if (conn) { plh_conn_close(conn); conn = NULL; }
    }
    have_orig_acc = SystemParametersInfoW(SPI_GETMOUSE, 0, orig_acc, 0) != 0;
    int acc[3] = { 0, 0, 0 };
    if (!SystemParametersInfoW(SPI_SETMOUSE, 0, acc, 0)) fprintf(stderr, "SPI_SETMOUSE failed\n");

    if (!dry) {
        InitializeCriticalSection(&q_lock);
        lock_init_done = 1;
        q_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!q_wake) { fprintf(stderr, "CreateEvent: %lu\n", GetLastError()); goto out; }
        worker_th = CreateThread(NULL, 0, worker_main, NULL, 0, NULL);
        if (!worker_th) { fprintf(stderr, "CreateThread: %lu\n", GetLastError()); goto out; }
    }

    const char *rc_env = getenv("PLH_INPUT_RECENTER");
    const char *mm_env = getenv("PLH_INPUT_MOUSE_MODE");
    if (rc_env && *rc_env && strcmp(rc_env, "auto") != 0) {
        recenter_enabled = strcmp(rc_env, "0") != 0;
    } else if (mm_env && (!strcmp(mm_env, "rel") || !strcmp(mm_env, "auto"))) {
        recenter_enabled = 1;
    }
    update_vscreen();

    HINSTANCE hi = GetModuleHandleW(NULL);
    hm = SetWindowsHookExW(WH_MOUSE_LL, mouse_ll, hi, 0);
    hk = SetWindowsHookExW(WH_KEYBOARD_LL, kbd_ll, hi, 0);
    if (!hm || !hk) { fprintf(stderr, "SetWindowsHookEx: %lu\n", GetLastError()); goto out; }

    /* A hidden top-level window: message-only windows do not get WM_DISPLAYCHANGE. */
    WNDCLASSW wc = { .lpfnWndProc = layout_proc, .hInstance = hi, .lpszClassName = L"PlhInputHookLayout" };
    if (!RegisterClassW(&wc) || !(lw = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, NULL, NULL, hi, NULL)))
        fprintf(stderr, "layout window: %lu\n", GetLastError());
    g_layout_wnd = lw;
    printf("READY%s%s%s\n", dry ? " dry-run" : "", passthrough ? " passthrough" : "", recenter_enabled ? " recenter" : "");
    fflush(stdout);
    if (secs > 0) SetTimer(NULL, 1, (UINT)secs * 1000, NULL);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_TIMER && !msg.hwnd) break;
        DispatchMessageW(&msg);
    }
    rc = 0;
out:
    g_layout_wnd = NULL;
    if (hm) { UnhookWindowsHookEx(hm); hm = NULL; }
    if (hk) { UnhookWindowsHookEx(hk); hk = NULL; }
    if (lw) { DestroyWindow(lw); lw = NULL; }
    if (worker_th) {
        EnterCriticalSection(&q_lock);
        worker_stop = 1;
        LeaveCriticalSection(&q_lock);
        if (q_wake) SetEvent(q_wake);
        WaitForSingleObject(worker_th, 5000);
        CloseHandle(worker_th);
    }
    if (have_orig_acc) SystemParametersInfoW(SPI_SETMOUSE, 0, orig_acc, 0);
    if (conn) {
        plh_conn_request(conn, PLH_MSG_INPUT_RELEASE_ALL, NULL, 0, NULL, 0, NULL, 1000);
        plh_conn_close(conn);
        conn = NULL;
    }
    if (q_wake) { CloseHandle(q_wake); q_wake = NULL; }
    if (lock_init_done) { DeleteCriticalSection(&q_lock); lock_init_done = 0; }
    if (rc == 0) printf("END sent=%ld failed=%ld\n", sent, failed);
    return rc;
}
