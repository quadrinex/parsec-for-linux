/* cap_detect.c — backend detection from the session, and output enumeration.
 * Owner: capture. Nothing hard-coded: everything comes from the environment and the display server. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cap_internal.h"

#define MOD "detect"

static int has_word(const char *list, const char *w)
{
    if (!list) return 0;
    size_t n = strlen(w);
    for (const char *p = list; (p = strcasestr(p, w)); p += n)
        if ((p == list || p[-1] == ':') && (p[n] == 0 || p[n] == ':')) return 1;
    return 0;
}

static const char *session_kind(void)
{
    const char *t = getenv("XDG_SESSION_TYPE");
    if (t && !strcasecmp(t, "wayland")) return "wayland";
    if (t && !strcasecmp(t, "x11")) return "x11";
    if (getenv("WAYLAND_DISPLAY")) return "wayland";
    if (getenv("DISPLAY")) return "x11";
    return "";
}

static int env_truthy(const char *name)
{
    const char *v = getenv(name);
    return v && v[0] && strcmp(v, "0") && strcasecmp(v, "false") && strcasecmp(v, "no");
}

static const char *detect_wayland_compositor(const char *de, int *is_kwin)
{
    const char *hypr = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    const char *sway = getenv("SWAYSOCK");
    *is_kwin = 0;

    if (hypr && hypr[0]) return "hyprland";
    if (sway && sway[0]) return "sway";
    if (env_truthy("KDE_FULL_SESSION") || has_word(de, "KDE")) {
        *is_kwin = 1;
        return "kwin";
    }
    if (has_word(de, "Hyprland")) return "hyprland";
    if (has_word(de, "sway")) return "sway";
    if (has_word(de, "GNOME") || has_word(de, "ubuntu")) return "gnome";
    if (has_word(de, "wlroots") || has_word(de, "river") || has_word(de, "wayfire") ||
        has_word(de, "labwc") || has_word(de, "niri"))
        return "wlroots";
    if (cap_wl_has_kwin_screencast()) {
        *is_kwin = 1;
        return "kwin";
    }
    return (de && de[0]) ? de : "wayland";
}

int cap_detect_order(const struct cap_backend_ops **order, int max)
{
    int n = 0;
    const char *kind = session_kind();
    const char *de = getenv("XDG_CURRENT_DESKTOP");
    if (max < 4) return 0;
    if (!strcmp(kind, "wayland")) {
        int is_kwin = 0;
        const char *comp = detect_wayland_compositor(de, &is_kwin);
        if (is_kwin) {
            /* KDE/KWin: zkde_screencast with no dialog, falling back to ScreenCast portal */
            order[n++] = &cap_backend_kwin;
            order[n++] = &cap_backend_portal;
#ifdef PLH_HAVE_X11
            if (getenv("DISPLAY") && n < max - 1) order[n++] = &cap_backend_x11;
#endif
            PLH_INFO(MOD, "compositor 'kwin' detected -> using kwin backend (fallback: portal)");
        } else {
            /* Hyprland, Sway/wlroots, GNOME, other Wayland compositors: ScreenCast portal first
             * to avoid unnecessary KWin protocol probe warnings. */
            order[n++] = &cap_backend_portal;
#ifdef PLH_HAVE_X11
            if (getenv("DISPLAY") && n < max - 1) order[n++] = &cap_backend_x11;
#endif
            PLH_INFO(MOD, "compositor '%s' detected -> using portal backend", comp);
        }
    } else if (!strcmp(kind, "x11")) {
#ifdef PLH_HAVE_X11
        order[n++] = &cap_backend_x11;
#else
        PLH_WARN(MOD, "X11 session detected but X11 capture backend is not compiled in");
#endif
    } else {
        order[n++] = &cap_backend_kwin;
        order[n++] = &cap_backend_portal;
#ifdef PLH_HAVE_X11
        order[n++] = &cap_backend_x11;
#endif
    }
    order[n] = NULL;
    PLH_INFO(MOD, "session=%s desktop=%s first backend=%s",
             kind[0] ? kind : "?", de ? de : "?", n > 0 ? order[0]->name : "none");
    return n;
}

int cap_outputs_query(struct plh_cap_output *out, int max)
{
    int n;
    if (!strcmp(session_kind(), "x11")) {
#ifdef PLH_HAVE_X11
        n = cap_outputs_query_x11(out, max);
#else
        n = -1;
#endif
    } else {
        n = cap_outputs_query_wl(out, max);
#ifdef PLH_HAVE_X11
        if (n < 0 && getenv("DISPLAY")) n = cap_outputs_query_x11(out, max);
#endif
    }
    for (int i = 0; i < n; i++)
        if (cap_output_is_virtual_name(out[i].name)) out[i].flags |= PLH_CAP_OUTPUT_VIRTUAL;
    return n;
}
