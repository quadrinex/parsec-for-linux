/* Prints the monitors Wine reports (EnumDisplayMonitors + EnumDisplayDevicesA) and logs
 * WM_DISPLAYCHANGE, to see whether Wine follows output hotplug live (S5). Observation only.
 * Usage: displaywatch.exe <seconds>  (polls every 250 ms, prints on every change) */
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char last[4096];
static DWORD t0;
static int ndisp;

struct strbuf {
    char *data;
    size_t cap;
    size_t len;
};

static void sb_appendf(struct strbuf *sb, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (sb->len + 1 >= sb->cap) return;
    va_start(ap, fmt);
    n = vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sb->cap - sb->len) sb->len = sb->cap - 1;
    else sb->len += (size_t)n;
}

static BOOL CALLBACK mon_cb(HMONITOR m, HDC dc, LPRECT r, LPARAM lp)
{
    struct strbuf *sb = (struct strbuf *)lp;
    MONITORINFOEXA mi = {.cbSize = sizeof(mi)};
    (void)dc; (void)r;
    if (GetMonitorInfoA(m, (MONITORINFO *)&mi))
        sb_appendf(sb, " [%s %ld,%ld %ldx%ld%s]", mi.szDevice, mi.rcMonitor.left, mi.rcMonitor.top,
                   mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                   (mi.dwFlags & MONITORINFOF_PRIMARY) ? " P" : "");
    return TRUE;
}

static void snapshot(const char *why)
{
    char cur[4096];
    struct strbuf sb = {.data = cur, .cap = sizeof(cur), .len = 0};
    DISPLAY_DEVICEA dd = {.cb = sizeof(dd)};
    int n = 0;
    cur[0] = '\0';
    EnumDisplayMonitors(NULL, NULL, mon_cb, (LPARAM)&sb);
    for (DWORD i = 0; EnumDisplayDevicesA(NULL, i, &dd, 0); i++) n++;
    sb_appendf(&sb, " devices=%d vscreen=%d,%d %dx%d", n, GetSystemMetrics(SM_XVIRTUALSCREEN),
               GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN));
    if (strcmp(cur, last) || !strcmp(why, "start")) {
        printf("t=%5lums %-8s%s\n", (unsigned long)(GetTickCount() - t0), why, cur); fflush(stdout);
        memcpy(last, cur, sb.len + 1);
    }
}

static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DISPLAYCHANGE) {
        ndisp++;
        printf("t=%5lums WM_DISPLAYCHANGE #%d bpp=%u %ux%u\n", (unsigned long)(GetTickCount() - t0), ndisp,
               (unsigned)w, (unsigned)LOWORD(l), (unsigned)HIWORD(l));
        fflush(stdout);
    }
    return DefWindowProcA(h, m, w, l);
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 20;
    if (secs < 1) secs = 1;
    if (secs > 86400) secs = 86400;
    DWORD limit_ms = (DWORD)secs * 1000U;
    WNDCLASSA wc = {.lpfnWndProc = wp, .lpszClassName = "dw", .hInstance = GetModuleHandleA(NULL)};
    if (!RegisterClassA(&wc)) {
        fprintf(stderr, "displaywatch: RegisterClassA failed (%lu)\n", (unsigned long)GetLastError());
        return 1;
    }
    HWND hwnd = CreateWindowA("dw", "dw", 0, 0, 0, 1, 1, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        fprintf(stderr, "displaywatch: CreateWindowA failed (%lu)\n", (unsigned long)GetLastError());
        return 1;
    }
    t0 = GetTickCount(); snapshot("start");
    while ((DWORD)(GetTickCount() - t0) < limit_ms) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
        snapshot("change");
        Sleep(250);
    }
    DestroyWindow(hwnd);
    printf("done, WM_DISPLAYCHANGE count=%d\n", ndisp);
    return 0;
}
