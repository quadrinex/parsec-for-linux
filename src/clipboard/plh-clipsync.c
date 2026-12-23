/* plh-clipsync.exe : Windows clipboard gateway <-> $XDG_RUNTIME_DIR/plh-bridge/clip files (UTF-8 text).
 * Runs in the dedicated prefix; plh-clipd.sh (Linux, Klipper) does the other half.
 * linux.txt : Linux -> Windows ; windows.txt : Windows -> Linux. Public APIs only. */
#include <windows.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLH_CLIP_MAX (16u << 20)

static char DIR[MAX_PATH];

static char *readfile(const char *p)
{
    HANDLE h = CreateFileA(p, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    DWORD hi = 0;
    DWORD n = GetFileSize(h, &hi);
    if (n == INVALID_FILE_SIZE || hi != 0 || n > PLH_CLIP_MAX) {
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

static void writefile(const char *name, const char *data)
{
    char tmp[MAX_PATH], dst[MAX_PATH];
    int tl = snprintf(tmp, sizeof tmp, "%s%s.tmp", DIR, name);
    int dl = snprintf(dst, sizeof dst, "%s%s", DIR, name);
    if (tl < 0 || (size_t)tl >= sizeof tmp || dl < 0 || (size_t)dl >= sizeof dst) return;
    size_t len = strlen(data);
    if (len > PLH_CLIP_MAX) return;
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

static BOOL set_text(const char *u8)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, u8, -1, NULL, 0);
    if (n <= 0 || (size_t)n > PLH_CLIP_MAX) return FALSE;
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

static char *get_text(BOOL *opened)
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
            if (n > 0 && (size_t)n <= PLH_CLIP_MAX) {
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

int main(int argc, char **argv)
{
    DWORD seq;
    unsigned long long ticks = 0;
    long once = 0;
    /* usage: plh-clipsync.exe <Unix directory, e.g. /run/user/1000/plh-bridge/clip> [--seconds N] */
    if (argc < 2 || argv[1][0] != '/') return 1;
    if (argc > 2) {
        if (argc < 4 || strcmp(argv[2], "--seconds") != 0) return 1;
        char *end = NULL;
        errno = 0;
        once = strtol(argv[3], &end, 10);
        if (errno != 0 || !end || end == argv[3] || *end != '\0' || once < 0) return 1;
    }
    int dl = snprintf(DIR, sizeof DIR, "Z:%s/", argv[1]);
    if (dl < 0 || (size_t)dl >= sizeof DIR) return 1;
    for (char *c = DIR; *c; c++) if (*c == '/') *c = '\\';
    char lp[MAX_PATH], rp[MAX_PATH];
    int lpl = snprintf(lp, sizeof lp, "%slinux.txt", DIR);
    int rpl = snprintf(rp, sizeof rp, "%slinux.reading", DIR);
    if (lpl < 0 || (size_t)lpl >= sizeof lp || rpl < 0 || (size_t)rpl >= sizeof rp) return 1;
    seq = GetClipboardSequenceNumber();
    for (;;) {
        if (MoveFileExA(lp, rp, MOVEFILE_REPLACE_EXISTING) ||
            GetFileAttributesA(rp) != INVALID_FILE_ATTRIBUTES) {
            char *l = readfile(rp);
            if (l) {
                if (set_text(l)) {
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
            char *t = get_text(&opened);
            if (opened) {
                seq = s;
                if (t) {
                    writefile("windows.txt", t);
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
