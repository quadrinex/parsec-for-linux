/* winctl.exe — tool to observe/drive windows INSIDE the Wine prefix.
 * Acts only on the prefix's Win32 windows (public Win32 APIs), never on the KDE desktop.
 *   winctl list | listall               : visible (or all) top-level windows + children
 *   winctl hide "<title>"               : hide the top-level window whose title is <title>
 *   winctl show "<title>"               : show, restore and raise the top-level window whose title
 *                                          is exactly <title> (also if hidden); exit 1 if none
 *   winctl click "<title>" "<button>"   : BM_CLICK on the button whose text contains <button>
 *                                          in the window whose title contains <title>
 *   winctl hotkey "<combo>"             : inject a local hotkey inside the Wine prefix
 *                                          (e.g. "ctrl+f1", "ctrl+f3"); tagged so plh-input-hook
 *                                          lets it reach Wine apps without forwarding to Linux
 * Build: x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -municode -o winctl.exe winctl.c
 */
#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include <wctype.h>

/* Matches plh-input-hook.c: kbd_ll ignores LLKHF_INJECTED events carrying this dwExtraInfo. */
#define PLH_WINCTL_EXTRA_INFO ((ULONG_PTR)0x504C4849u)

static const wchar_t *g_title, *g_button;
static HWND g_found, g_found_fallback;

static BOOL CALLBACK child_list(HWND h, LPARAM depth)
{
    wchar_t cls[128] = {0}, txt[256] = {0};
    GetClassNameW(h, cls, 128);
    GetWindowTextW(h, txt, 256);
    wprintf(L"%*s  child %p class=%ls text=\"%ls\" vis=%d en=%d\n", (int)depth, L"", (void *)h, cls, txt,
            IsWindowVisible(h), IsWindowEnabled(h));
    return TRUE;
}

static BOOL CALLBACK top_list(HWND h, LPARAM l)
{
    wchar_t cls[128] = {0}, txt[256] = {0};
    DWORD pid = 0;
    RECT r = {0};
    if (!l && !IsWindowVisible(h)) return TRUE;
    GetClassNameW(h, cls, 128);
    GetWindowTextW(h, txt, 256);
    GetWindowRect(h, &r);
    GetWindowThreadProcessId(h, &pid);
    wprintf(L"top %p pid=%lu class=%ls text=\"%ls\" rect=%ld,%ld-%ld,%ld vis=%d\n", (void *)h, pid, cls, txt,
            r.left, r.top, r.right, r.bottom, IsWindowVisible(h));
    EnumChildWindows(h, child_list, 2);
    return TRUE;
}

static BOOL CALLBACK child_find(HWND h, LPARAM l)
{
    (void)l;
    wchar_t txt[256] = {0};
    GetWindowTextW(h, txt, 256);
    if (wcsstr(txt, g_button) && IsWindowVisible(h)) { g_found = h; return FALSE; }
    return TRUE;
}

static BOOL CALLBACK top_find(HWND h, LPARAM l)
{
    (void)l;
    wchar_t txt[256] = {0};
    if (!IsWindowVisible(h)) return TRUE;
    GetWindowTextW(h, txt, 256);
    if (wcsstr(txt, g_title)) EnumChildWindows(h, child_find, 0);
    return g_found == NULL;
}

static BOOL CALLBACK top_show(HWND h, LPARAM l)
{
    (void)l;
    wchar_t txt[256] = {0};
    if (GetWindowTextW(h, txt, 256) && !wcscmp(txt, g_title) && GetParent(h) == NULL) {
        DWORD style = (DWORD)GetWindowLongW(h, GWL_STYLE);
        DWORD exstyle = (DWORD)GetWindowLongW(h, GWL_EXSTYLE);
        BOOL is_main = GetWindow(h, GW_OWNER) == NULL
                    && !(exstyle & WS_EX_TOOLWINDOW)
                    && (style & (WS_OVERLAPPEDWINDOW | WS_VISIBLE));
        if (IsWindowVisible(h) && is_main) { g_found = h; return FALSE; }
        if (!g_found && is_main) g_found = h;
        else if (!g_found_fallback) g_found_fallback = h;
    }
    return TRUE;
}

static WORD parse_key_token(const wchar_t *tok)
{
    wchar_t buf[32];
    size_t n = wcslen(tok);
    if (n == 0 || n >= 32) return 0;
    for (size_t i = 0; i <= n; i++) buf[i] = (wchar_t)towlower(tok[i]);

    if (!wcscmp(buf, L"ctrl") || !wcscmp(buf, L"control") || !wcscmp(buf, L"lctrl")) return VK_LCONTROL;
    if (!wcscmp(buf, L"rctrl")) return VK_RCONTROL;
    if (!wcscmp(buf, L"alt") || !wcscmp(buf, L"lalt")) return VK_LMENU;
    if (!wcscmp(buf, L"ralt")) return VK_RMENU;
    if (!wcscmp(buf, L"shift") || !wcscmp(buf, L"lshift")) return VK_LSHIFT;
    if (!wcscmp(buf, L"rshift")) return VK_RSHIFT;
    if (!wcscmp(buf, L"win") || !wcscmp(buf, L"super") || !wcscmp(buf, L"lwin")) return VK_LWIN;
    if (!wcscmp(buf, L"enter") || !wcscmp(buf, L"return")) return VK_RETURN;
    if (!wcscmp(buf, L"esc") || !wcscmp(buf, L"escape")) return VK_ESCAPE;
    if (!wcscmp(buf, L"backspace")) return VK_BACK;
    if (!wcscmp(buf, L"tab")) return VK_TAB;
    if (!wcscmp(buf, L"space")) return VK_SPACE;
    if (!wcscmp(buf, L"minus")) return VK_OEM_MINUS;
    if (!wcscmp(buf, L"equal")) return VK_OEM_PLUS;
    if (!wcscmp(buf, L"lbracket")) return VK_OEM_4;
    if (!wcscmp(buf, L"rbracket")) return VK_OEM_6;
    if (!wcscmp(buf, L"backslash")) return VK_OEM_5;
    if (!wcscmp(buf, L"semicolon")) return VK_OEM_1;
    if (!wcscmp(buf, L"apostrophe")) return VK_OEM_7;
    if (!wcscmp(buf, L"grave") || !wcscmp(buf, L"backtick")) return VK_OEM_3;
    if (!wcscmp(buf, L"comma")) return VK_OEM_COMMA;
    if (!wcscmp(buf, L"period")) return VK_OEM_PERIOD;
    if (!wcscmp(buf, L"slash")) return VK_OEM_2;
    if (!wcscmp(buf, L"printscreen")) return VK_SNAPSHOT;
    if (!wcscmp(buf, L"insert")) return VK_INSERT;
    if (!wcscmp(buf, L"home")) return VK_HOME;
    if (!wcscmp(buf, L"pageup") || !wcscmp(buf, L"pgup")) return VK_PRIOR;
    if (!wcscmp(buf, L"delete") || !wcscmp(buf, L"del")) return VK_DELETE;
    if (!wcscmp(buf, L"end")) return VK_END;
    if (!wcscmp(buf, L"pagedown") || !wcscmp(buf, L"pgdn")) return VK_NEXT;
    if (!wcscmp(buf, L"right")) return VK_RIGHT;
    if (!wcscmp(buf, L"left")) return VK_LEFT;
    if (!wcscmp(buf, L"down")) return VK_DOWN;
    if (!wcscmp(buf, L"up")) return VK_UP;
    if (buf[0] == L'f' && buf[1] >= L'1' && buf[1] <= L'9') {
        unsigned long fn = wcstoul(buf + 1, NULL, 10);
        if (fn >= 1 && fn <= 24) return (WORD)(VK_F1 + fn - 1);
    }
    if (n == 1 && buf[0] >= L'a' && buf[0] <= L'z') return (WORD)('A' + (buf[0] - L'a'));
    if (n == 1 && buf[0] >= L'0' && buf[0] <= L'9') return (WORD)buf[0];
    return 0;
}

static int send_hotkey(const wchar_t *spec)
{
    WORD vks[8];
    int n = 0;
    wchar_t copy[128];
    if (wcslen(spec) >= 128) return 1;
    wcscpy(copy, spec);

    wchar_t *p = copy;
    while (*p && n < 8) {
        wchar_t *plus = wcschr(p, L'+');
        if (plus) *plus = L'\0';
        WORD vk = parse_key_token(p);
        if (!vk) {
            fwprintf(stderr, L"unknown key token: %ls\n", p);
            return 2;
        }
        vks[n++] = vk;
        if (!plus) break;
        p = plus + 1;
    }
    if (n == 0) return 2;

    INPUT down[8], up[8];
    ZeroMemory(down, sizeof down);
    ZeroMemory(up, sizeof up);
    for (int i = 0; i < n; i++) {
        WORD scan = (WORD)MapVirtualKeyW(vks[i], MAPVK_VK_TO_VSC);
        down[i].type = INPUT_KEYBOARD;
        down[i].ki.wVk = vks[i];
        down[i].ki.wScan = scan;
        down[i].ki.dwExtraInfo = PLH_WINCTL_EXTRA_INFO;

        int j = n - 1 - i;
        up[j].type = INPUT_KEYBOARD;
        up[j].ki.wVk = vks[i];
        up[j].ki.wScan = scan;
        up[j].ki.dwFlags = KEYEVENTF_KEYUP;
        up[j].ki.dwExtraInfo = PLH_WINCTL_EXTRA_INFO;
    }

    if (SendInput((UINT)n, down, sizeof(INPUT)) != (UINT)n) {
        fwprintf(stderr, L"SendInput down failed (%lu)\n", GetLastError());
        return 1;
    }
    Sleep(80);
    if (SendInput((UINT)n, up, sizeof(INPUT)) != (UINT)n) {
        fwprintf(stderr, L"SendInput up failed (%lu)\n", GetLastError());
        return 1;
    }
    wprintf(L"hotkey %ls sent\n", spec);
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc >= 2 && (!wcscmp(argv[1], L"list") || !wcscmp(argv[1], L"listall"))) {
        EnumWindows(top_list, !wcscmp(argv[1], L"listall"));
        return 0;
    }
    if (argc >= 3 && !wcscmp(argv[1], L"hotkey")) {
        return send_hotkey(argv[2]);
    }
    if (argc >= 4 && !wcscmp(argv[1], L"click")) {
        g_title = argv[2];
        g_button = argv[3];
        EnumWindows(top_find, 0);
        if (!g_found) { fwprintf(stderr, L"button not found\n"); return 1; }
        if (!IsWindowEnabled(g_found)) { fwprintf(stderr, L"button disabled\n"); return 2; }
        PostMessageW(g_found, BM_CLICK, 0, 0); /* Post: does not block if the page starts a long operation */
        wprintf(L"clicked %p\n", (void *)g_found);
        return 0;
    }
    if (argc >= 3 && !wcscmp(argv[1], L"hide")) {
        g_title = argv[2];
        g_found = NULL; g_found_fallback = NULL;
        EnumWindows(top_show, 0);
        if (!g_found) g_found = g_found_fallback;
        if (!g_found) return 1;
        ShowWindow(g_found, SW_HIDE);
        wprintf(L"hidden %p\n", (void *)g_found);
        return 0;
    }
    if (argc >= 3 && !wcscmp(argv[1], L"show")) {
        g_title = argv[2];
        g_found = NULL; g_found_fallback = NULL;
        EnumWindows(top_show, 0);
        if (!g_found) g_found = g_found_fallback;
        if (!g_found) { fwprintf(stderr, L"window not found\n"); return 1; }
        ShowWindow(g_found, SW_SHOW);
        if (IsIconic(g_found)) ShowWindow(g_found, SW_RESTORE);
        SetForegroundWindow(g_found);
        wprintf(L"shown %p\n", (void *)g_found);
        return 0;
    }
    fwprintf(stderr, L"usage: winctl list | winctl show|hide <title> | winctl click <title> <button> | winctl hotkey <combo>\n");
    return 64;
}
