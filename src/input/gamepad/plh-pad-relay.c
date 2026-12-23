/* plh-pad-relay.exe — PE, dedicated prefix. Installs/starts plh-vigem.sys, publishes the ViGEmBus
 * device interface (volatile registry keys, redone at every wineserver start), then relays the
 * gamepad events queued by the driver to plh-bridge (input service, PLH_MSG_INPUT_GAMEPAD).
 *
 * Usage: plh-pad-relay.exe [--install PATH_TO_SYS] [--setup-only] [--uninstall] [--seconds N] [-v]
 * --uninstall stops and deletes the driver service and its file, then exits (prefix left clean).
 * Prints READY once the interface is published. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../bridge/client/plh_client.h"
#include "plh_pad_drv.h"

#define SVC_NAME L"PlhVigem"
#define CLS L"System\\CurrentControlSet\\Control\\DeviceClasses\\{96E42B22-F5E9-42F8-B043-ED0F932F014F}"
#define IFK L"##?#ROOT#PLHVIGEM#0001#{96E42B22-F5E9-42F8-B043-ED0F932F014F}"
#define INST L"ROOT\\PLHVIGEM\\0001"
#define SYM  L"\\\\?\\ROOT#PLHVIGEM#0001#{96E42B22-F5E9-42F8-B043-ED0F932F014F}"

static int verbose;

struct relay_ctx {
    HANDLE dev;
    CRITICAL_SECTION dev_lock;
    volatile LONG bridge_dead;
};

static void on_bridge_event(void *user, const struct plh_msg_hdr *h, const void *payload)
{
    struct relay_ctx *ctx = (struct relay_ctx *)user;
    if (h->type == PLH_MSG_BYE) {
        InterlockedExchange(&ctx->bridge_dead, 1);
        return;
    }
    if (h->type == PLH_MSG_INPUT_GAMEPAD_FF && payload && h->size >= sizeof(struct plh_input_gamepad_ff)) {
        const struct plh_input_gamepad_ff *ff = (const struct plh_input_gamepad_ff *)payload;
        if (ff->index >= PLH_PAD_SLOTS) return;
        struct plh_pad_ff_req req;
        req.index = ff->index;
        req.large_motor = ff->large_motor;
        req.small_motor = ff->small_motor;
        req.led = ff->led;
        req.reserved = 0;
        DWORD ret = 0;
        EnterCriticalSection(&ctx->dev_lock);
        BOOL ok = DeviceIoControl(ctx->dev, IOCTL_PLH_PAD_SET_FF, &req, sizeof req, NULL, 0, &ret, NULL);
        LeaveCriticalSection(&ctx->dev_lock);
        if (verbose) {
            printf("ff slot %u large=%u small=%u led=%u (%s)\n",
                   req.index, req.large_motor, req.small_motor, req.led, ok ? "ok" : "err");
            fflush(stdout);
        }
    }
}

static int connect_bridge(struct relay_ctx *ctx, struct plh_conn **out_conn)
{
    struct plh_conn *c = NULL;
    struct plh_hello_reply hr;
    int st = plh_conn_open(&c, PLH_CLIENT_INPUT, "plh-pad-relay", &hr);
    if (st != PLH_OK) return st;
    if (!(hr.services & (1u << PLH_SVC_INPUT))) {
        plh_conn_close(c);
        return PLH_E_NOENT;
    }
    InterlockedExchange(&ctx->bridge_dead, 0);
    plh_conn_set_event_cb(c, on_bridge_event, ctx);
    st = plh_conn_start_reader(c);
    if (st != PLH_OK) {
        plh_conn_close(c);
        return st;
    }
    *out_conn = c;
    return PLH_OK;
}

static void disconnect_bridge(struct plh_conn **pconn)
{
    if (*pconn) {
        plh_conn_close(*pconn);
        *pconn = NULL;
    }
}

static int put_sz(HKEY k, const WCHAR *name, const WCHAR *v)
{ return RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)v, (DWORD)((wcslen(v) + 1) * sizeof(WCHAR))) == 0; }
static int put_dw(HKEY k, const WCHAR *name, DWORD v)
{ return RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE *)&v, 4) == 0; }

static HKEY vkey(const WCHAR *path)
{
    HKEY k;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, path, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &k, NULL)) return NULL;
    return k;
}

/* What Wine's setupapi needs to list a device interface (derived from the keys Wine itself creates). */
static int publish_interface(void)
{
    HKEY k;
    if (!(k = vkey(L"System\\CurrentControlSet\\Enum\\ROOT\\PLHVIGEM\\0001"))) return 0;
    put_dw(k, L"Phantom", 0);
    put_sz(k, L"ClassGUID", L"{4d36e97d-e325-11ce-bfc1-08002be10318}");   /* "System" class */
    RegCloseKey(k);
    if (!(k = vkey(CLS L"\\" IFK))) return 0;
    put_sz(k, L"DeviceInstance", INST); RegCloseKey(k);
    if (!(k = vkey(CLS L"\\" IFK L"\\#"))) return 0;
    put_sz(k, L"SymbolicLink", SYM); RegCloseKey(k);
    if (!(k = vkey(CLS L"\\" IFK L"\\#\\Control"))) return 0;
    put_dw(k, L"Linked", 1); RegCloseKey(k);
    return 1;
}

static int build_driver_path(WCHAR dst[MAX_PATH], int create_dir)
{
    static const WCHAR sub[] = L"\\drivers";
    static const WCHAR file[] = L"\\plh-vigem.sys";
    const size_t sub_len = (sizeof sub / sizeof sub[0]) - 1;
    const size_t file_len = (sizeof file / sizeof file[0]) - 1;
    UINT slen = GetSystemDirectoryW(dst, MAX_PATH);
    if (slen == 0 || slen >= MAX_PATH) { fprintf(stderr, "GetSystemDirectoryW failed\n"); return 0; }
    if (dst[slen - 1] == L'\\') slen--;
    if ((size_t)slen + sub_len + file_len + 1 > MAX_PATH) { fprintf(stderr, "driver path too long\n"); return 0; }
    memcpy(dst + slen, sub, (sub_len + 1) * sizeof(WCHAR));
    if (create_dir) CreateDirectoryW(dst, NULL);
    memcpy(dst + slen + sub_len, file, (file_len + 1) * sizeof(WCHAR));
    return 1;
}

static int install_driver(const char *src)
{
    WCHAR dst[MAX_PATH];
    if (!build_driver_path(dst, 1)) return 0;
    if (src) {
        WCHAR wsrc[MAX_PATH];
        int wlen = MultiByteToWideChar(CP_UTF8, 0, src, -1, wsrc, MAX_PATH);
        if (wlen <= 0 || wlen > MAX_PATH) { fprintf(stderr, "driver source path too long or invalid\n"); return 0; }
        /* the service may hold the file; copy over it only when stopped (below) */
        SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
        if (!m) return 0;
        SC_HANDLE s = OpenServiceW(m, SVC_NAME, SERVICE_ALL_ACCESS);
        SERVICE_STATUS ss;
        if (s) { ControlService(s, SERVICE_CONTROL_STOP, &ss); Sleep(300); CloseServiceHandle(s); }
        if (!CopyFileW(wsrc, dst, FALSE)) { fprintf(stderr, "copy driver: %lu\n", GetLastError()); CloseServiceHandle(m); return 0; }
        CloseServiceHandle(m);
    }
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!m) return 0;
    SC_HANDLE s = OpenServiceW(m, SVC_NAME, SERVICE_ALL_ACCESS);
    if (!s)
        s = CreateServiceW(m, SVC_NAME, SVC_NAME, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START,
                           SERVICE_ERROR_NORMAL, dst, NULL, NULL, NULL, NULL, NULL);
    int ok = 0;
    if (s) {   /* start through a fresh handle: starting on the CreateService handle fails (1055) in a fresh prefix */
        CloseServiceHandle(s);
        Sleep(500);
        s = OpenServiceW(m, SVC_NAME, SERVICE_ALL_ACCESS);
    }
    if (s) {
        /* in a fresh prefix services.exe keeps its database locked (1055) for ~40 s after the first start */
        for (int t = 0; t < 60 && !ok; t++) {
            SERVICE_STATUS ss;
            ok = StartServiceW(s, 0, NULL) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING ||
                 (QueryServiceStatus(s, &ss) && ss.dwCurrentState == SERVICE_RUNNING);
            if (!ok) {
                DWORD e = GetLastError();
                if (e != ERROR_SERVICE_DATABASE_LOCKED && e != ERROR_SERVICE_REQUEST_TIMEOUT) { fprintf(stderr, "StartService: %lu\n", e); break; }
                if (t == 0) fprintf(stderr, "StartService: %lu (service database busy, waiting)\n", e);
                Sleep(2000);
            }
        }
        CloseServiceHandle(s);
    } else fprintf(stderr, "CreateService: %lu\n", GetLastError());
    CloseServiceHandle(m);
    return ok;
}

static int uninstall_driver(void)
{
    WCHAR dst[MAX_PATH];
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!m) return 0;
    SC_HANDLE s = OpenServiceW(m, SVC_NAME, SERVICE_ALL_ACCESS);
    if (s) {
        SERVICE_STATUS ss;
        ControlService(s, SERVICE_CONTROL_STOP, &ss);
        Sleep(300);
        DeleteService(s);
        CloseServiceHandle(s);
    }
    CloseServiceHandle(m);
    if (build_driver_path(dst, 0)) DeleteFileW(dst);
    return 1;
}

int main(int argc, char **argv)
{
    const char *sys = NULL;
    int secs = 0, setup_only = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--install") && i + 1 < argc) sys = argv[++i];
        else if (!strcmp(argv[i], "--setup-only")) setup_only = 1;
        else if (!strcmp(argv[i], "--uninstall")) return uninstall_driver() ? 0 : 1;
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) secs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else { fprintf(stderr, "usage: plh-pad-relay.exe [--install PATH_TO_SYS] [--setup-only] [--uninstall] [--seconds N] [-v]\n"); return 2; }
    }
    if (!install_driver(sys)) return 1;
    if (!publish_interface()) { fprintf(stderr, "cannot publish the device interface\n"); return 1; }
    HANDLE dev = CreateFileW(L"\\\\.\\PlhPad", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (dev == INVALID_HANDLE_VALUE) { fprintf(stderr, "open \\\\.\\PlhPad: %lu\n", GetLastError()); return 1; }
    printf("READY\n"); fflush(stdout);
    if (setup_only) { CloseHandle(dev); return 0; }

    struct relay_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.dev = dev;
    InitializeCriticalSection(&ctx.dev_lock);

    struct plh_conn *conn = NULL;
    int st = PLH_E_IO;
    for (int t = 0; t < 100 && st != PLH_OK; t++) {
        st = connect_bridge(&ctx, &conn);
        if (st == PLH_E_NOENT) {
            fprintf(stderr, "plh-pad-relay: input service missing from the bridge\n");
            DeleteCriticalSection(&ctx.dev_lock);
            CloseHandle(dev);
            return 1;
        }
        if (st != PLH_OK) Sleep(200);
    }
    if (st != PLH_OK) {
        fprintf(stderr, "plh-pad-relay: bridge unavailable (%d)\n", st);
        DeleteCriticalSection(&ctx.dev_lock);
        CloseHandle(dev);
        return 1;
    }

    struct plh_input_gamepad state[PLH_PAD_SLOTS];
    memset(state, 0, sizeof state);
    DWORD end = secs > 0 ? GetTickCount() + (DWORD)secs * 1000 : 0;
    DWORD next_reconn = 0;
    for (;;) {
        if (conn && InterlockedCompareExchange(&ctx.bridge_dead, 0, 0)) {
            fprintf(stderr, "plh-pad-relay: bridge connection lost, reconnecting\n");
            disconnect_bridge(&conn);
            next_reconn = GetTickCount() + 500;
        }
        if (!conn) {
            DWORD now = GetTickCount();
            if ((LONG)(now - next_reconn) >= 0) {
                if (connect_bridge(&ctx, &conn) == PLH_OK) {
                    fprintf(stderr, "plh-pad-relay: reconnected to bridge\n");
                    for (uint32_t s = 0; s < PLH_PAD_SLOTS; s++) {
                        if (state[s].connected &&
                            plh_conn_send(conn, PLH_MSG_INPUT_GAMEPAD, &state[s], sizeof state[s]) != PLH_OK) {
                            disconnect_bridge(&conn);
                            next_reconn = GetTickCount() + 500;
                            break;
                        }
                    }
                } else {
                    next_reconn = now + 500;
                }
            }
        }

        struct plh_pad_evt ev[32];
        DWORD n = 0;
        EnterCriticalSection(&ctx.dev_lock);
        BOOL ok = DeviceIoControl(dev, IOCTL_PLH_PAD_GET_EVENTS, NULL, 0, ev, sizeof ev, &n, NULL);
        LeaveCriticalSection(&ctx.dev_lock);
        if (!ok) { fprintf(stderr, "GET_EVENTS: %lu\n", GetLastError()); break; }
        n /= sizeof ev[0];
        for (DWORD i = 0; i < n; i++) {
            if (ev[i].slot >= PLH_PAD_SLOTS) {
                fprintf(stderr, "plh-pad-relay: ignoring invalid slot %u\n", ev[i].slot);
                continue;
            }
            struct plh_input_gamepad *g = &state[ev[i].slot];
            g->index = ev[i].slot;
            if (ev[i].type == PLH_PAD_EVT_PLUG) { memset(g, 0, sizeof *g); g->index = ev[i].slot; g->connected = 1; }
            else if (ev[i].type == PLH_PAD_EVT_UNPLUG) { memset(g, 0, sizeof *g); g->index = ev[i].slot; }
            else {
                g->connected = 1; g->buttons = ev[i].buttons; g->left_trigger = ev[i].lt; g->right_trigger = ev[i].rt;
                g->lx = ev[i].lx; g->ly = ev[i].ly; g->rx = ev[i].rx; g->ry = ev[i].ry;
            }
            if (verbose) { printf("slot %u type %u connected %u buttons %04x\n", g->index, ev[i].type, g->connected, g->buttons); fflush(stdout); }
            if (conn && plh_conn_send(conn, PLH_MSG_INPUT_GAMEPAD, g, sizeof *g) != PLH_OK) {
                fprintf(stderr, "plh-pad-relay: bridge send failed, reconnecting\n");
                disconnect_bridge(&conn);
                next_reconn = GetTickCount() + 500;
            }
        }
        if (end && (LONG)(GetTickCount() - end) >= 0) break;
        if (!n) Sleep(4);
    }
    disconnect_bridge(&conn);   /* joins reader thread cleanly; the bridge releases this client's virtual pads */
    DeleteCriticalSection(&ctx.dev_lock);
    CloseHandle(dev);
    return 0;
}
