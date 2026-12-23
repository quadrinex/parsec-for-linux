/* Layout parsers and HiDPI / virtual-only translation unit tests (no injection). */
#include <stdio.h>
#include <string.h>
#include "plh_input.h"
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static struct plh_output mk_out(const char *name, int x, int y, int w, int h, int prio, uint32_t scale)
{
    struct plh_output o;
    memset(&o, 0, sizeof o);
    snprintf(o.name, sizeof o.name, "%s", name);
    o.x = x; o.y = y; o.w = w; o.h = h;
    o.priority = prio;
    o.scale_x1000 = scale;
    return o;
}

int main(void)
{
    struct plh_output o[8];
    int n = plh_parse_wlr_randr("DP-1 \"Dell\"\n  Enabled: yes\n  Modes:\n    1280x720 px, 60 Hz\n    2560x1440 px, 60 Hz (current)\n  Position: 0,0\n  Scale: 1.250000\n"
                                "HDMI-A-1 \"x\"\n  Enabled: yes\n  Modes:\n    1920x1080 px, 60 Hz (current)\n  Position: 2560,0\n"
                                "eDP-1 \"off\"\n  Enabled: no\n  Modes:\n    1920x1080 px, 60 Hz (current)\n  Position: 0,0\n", o, 8);
    CHECK(n == 2); CHECK(o[0].w == 2560 && o[0].h == 1440 && o[0].priority == 1 && o[0].scale_x1000 == 1250);
    CHECK(o[1].x == 2560 && o[1].w == 1920 && o[1].scale_x1000 == 1000);
    plh_rect b = plh_outputs_bounds(o, n); CHECK(b.w == 4480 && b.h == 1440);
    n = plh_parse_xrandr("Screen 0: minimum 8 x 8, current 5760 x 1080, maximum 32767 x 32767\nHDMI-1 connected 1920x1080+0+0 (normal) 509mm x 286mm\n"
                         "   1920x1080     60.00*+\nDP-2 connected primary 1920x1080+1920+0 (normal left) 509mm\nDP-3 disconnected (normal)\n", o, 8);
    CHECK(n == 2); CHECK(o[1].x == 1920 && o[1].priority == 1 && !strcmp(o[1].name, "DP-2"));
    n = plh_parse_sway_json("[{\"name\": \"DP-1\", \"scale\": 1.5, \"rect\": {\"x\": 0, \"y\": 0, \"width\": 1920, \"height\": 1080}},"
                            "{\"name\": \"DP-2\", \"rect\": {\"x\": -1080, \"y\": -200, \"width\": 1080, \"height\": 1920}}]", o, 8);
    CHECK(n == 2); CHECK(o[0].scale_x1000 == 1500 && o[1].x == -1080 && o[1].h == 1920 && o[0].priority == 1);
    b = plh_outputs_bounds(o, n); CHECK(b.x == -1080 && b.y == -200 && b.w == 3000 && b.h == 1920);

    /* kscreen-doctor -o fractional Scale parsing */
    n = plh_parse_kscreen("Output: 1 DP-1 uuid\n\tenabled\n\tpriority 1\n\tGeometry: 0,0 2048x1152\n\tScale: 1.25\n"
                          "Output: 2 HDMI-A-1 uuid\n\tenabled\n\tpriority 2\n\tGeometry: 2048,0 2560x1440\n\tScale: 1.5\n", o, 8);
    CHECK(n == 2);
    CHECK(o[0].w == 2048 && o[0].h == 1152 && o[0].scale_x1000 == 1250);
    CHECK(o[1].x == 2048 && o[1].w == 2560 && o[1].h == 1440 && o[1].scale_x1000 == 1500);

    /* HiDPI 125% single monitor: KWin logical 2048x1152 (scale 1.25), Wine reports physical 2560x1440 */
    {
        struct plh_output k[1] = { mk_out("DP-1", 0, 0, 2048, 1152, 1, 1250) };
        plh_rect win[1] = { { 0, 0, 2560, 1440 } };
        struct plh_layout_map lm;
        int tx = -1, ty = -1, kx = 0, ky = 0;
        CHECK(plh_layout_translation(win, 1, 0, k, 1, &tx, &ty) == 0 && tx == 0 && ty == 0);
        CHECK(plh_layout_match(win, 1, 0, k, 1, &lm) == 0 && lm.scaled == 1 && lm.nmon == 1);
        plh_layout_map_point(&lm, 0, 0, &kx, &ky);       CHECK(kx == 0 && ky == 0);
        plh_layout_map_point(&lm, 1280, 720, &kx, &ky);  CHECK(kx == 1024 && ky == 576);
        plh_layout_map_point(&lm, 2559, 1439, &kx, &ky); CHECK(kx == 2047 && ky == 1151);
        /* Out-of-bounds negative point must stay negative (not round to 0) */
        plh_layout_map_point(&lm, -1, -1, &kx, &ky);     CHECK(kx < 0 && ky < 0);
    }

    /* HiDPI 125% single monitor where Wine already reports logical 2048x1152: stays unscaled 1:1 */
    {
        struct plh_output k[1] = { mk_out("DP-1", 0, 0, 2048, 1152, 1, 1250) };
        plh_rect win[1] = { { 0, 0, 2048, 1152 } };
        struct plh_layout_map lm;
        CHECK(plh_layout_match(win, 1, 0, k, 1, &lm) == 0 && lm.scaled == 0 && lm.tx == 0 && lm.ty == 0);
    }

    /* HiDPI 150% + 100% dual monitor mixed DPI: 4K@150% (2560x1440 logical) left of 1080p@100% (primary) */
    {
        struct plh_output k[2] = {
            mk_out("DP-1", 0, 0, 2560, 1440, 2, 1500),
            mk_out("DP-2", 2560, 0, 1920, 1080, 1, 1000),
        };
        /* Wine puts primary (1920x1080) at 0,0 and physical 3840x2160 monitor to its left at -3840,0 */
        plh_rect win[2] = {
            { 0, 0, 1920, 1080 },
            { -3840, 0, 3840, 2160 },
        };
        struct plh_layout_map lm;
        int kx = 0, ky = 0;
        CHECK(plh_layout_match(win, 2, 0, k, 2, &lm) == 0 && lm.scaled == 1 && lm.tx == 2560 && lm.ty == 0);
        plh_layout_map_point(&lm, 960, 540, &kx, &ky);    CHECK(kx == 3520 && ky == 540);
        plh_layout_map_point(&lm, -1920, 1080, &kx, &ky); CHECK(kx == 1280 && ky == 720);
        plh_layout_map_point(&lm, -3840, 0, &kx, &ky);    CHECK(kx == 0 && ky == 0);
    }

    /* Virtual-only layout (all physical monitors off): snapshot and translation anchor on Virtual-plh-virtual */
    {
        struct plh_output kv[1] = { mk_out("Virtual-plh-virtual", 100, 50, 1920, 1080, 1, 1000) };
        plh_rect desk;
        int tx = 0, ty = 0;
        CHECK(plh_layout_snapshot(kv, 1, &desk, &tx, &ty) == 0);
        CHECK(desk.x == 100 && desk.y == 50 && desk.w == 1920 && desk.h == 1080 && tx == 100 && ty == 50);
        plh_rect winv[1] = { { 0, 0, 1920, 1080 } };
        struct plh_layout_map lm;
        CHECK(plh_layout_match(winv, 1, 0, kv, 1, &lm) == 0 && lm.scaled == 0 && lm.tx == 100 && lm.ty == 50);
    }

    puts(fails ? "layout: FAIL" : "layout: ok");
    return fails != 0;
}
