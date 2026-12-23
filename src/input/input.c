/* input.c — common facade for the backends. */
#include <errno.h>
#include "plh_input.h"

int plh_input_key_evdev(plh_input *in, int code, int down)
{
    if (!in || code <= 0 || code > 0x2ff) return -EINVAL;
    return in->ops->key(in, code, down);
}

int plh_input_key_scancode(plh_input *in, unsigned scan, int extended, int down)
{
    int c = plh_scancode_to_evdev(scan, extended);
    return c ? plh_input_key_evdev(in, c, down) : -ENOENT;
}

int plh_input_key_vk(plh_input *in, unsigned vk, int extended, int down)
{
    int c = plh_vk_to_evdev(vk, extended);
    return c ? plh_input_key_evdev(in, c, down) : -ENOENT;
}

int plh_input_move_rel(plh_input *in, int dx, int dy)
{
    if (!in) return -EINVAL;
    if (!dx && !dy) return 0;
    return in->ops->move_rel(in, dx, dy);
}

int plh_input_move_abs(plh_input *in, int x, int y)
{
    if (!in || in->desktop.w <= 0 || in->desktop.h <= 0) return -EINVAL;
    const plh_rect *d = &in->desktop;
    int64_t max_x = (int64_t)d->x + (int64_t)d->w - 1;
    int64_t max_y = (int64_t)d->y + (int64_t)d->h - 1;
    if (x < d->x) x = d->x;
    if (y < d->y) y = d->y;
    if ((int64_t)x > max_x) x = (int)max_x;
    if ((int64_t)y > max_y) y = (int)max_y;
    return in->ops->move_abs(in, x, y);
}

int plh_input_button(plh_input *in, enum plh_button b, int down)
{
    if (!in || (int)b < 0 || b >= PLH_BTN_COUNT) return -EINVAL;
    return in->ops->button(in, b, down);
}

int plh_input_wheel(plh_input *in, int v120, int h120)
{
    if (!in) return -EINVAL;
    if (!v120 && !h120) return 0;
    return in->ops->wheel(in, v120, h120);
}

void plh_input_close(plh_input *in)
{
    if (in) in->ops->close(in);
}

/* Same arithmetic as wineserver (queue.c): x = left + ((nx * width) >> 16), avoiding signed shift of negatives. */
void plh_norm65535_to_px(const plh_rect *r, int nx, int ny, int *px, int *py)
{
    if (!r || !px || !py) return;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    uint64_t w = r->w > 0 ? (uint64_t)r->w : 0;
    uint64_t h = r->h > 0 ? (uint64_t)r->h : 0;
    *px = r->x + (int)(((uint64_t)(unsigned)nx * w) >> 16);
    *py = r->y + (int)(((uint64_t)(unsigned)ny * h) >> 16);
}
