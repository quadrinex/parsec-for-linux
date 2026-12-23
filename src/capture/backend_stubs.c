/* backend_stubs.c — stubs for backends compiled out. Owner: capture. */
#include "cap_internal.h"

#ifndef PLH_HAVE_KWIN
static int kwin_start(struct cap_stream *s, const struct plh_cap_output *o) { (void)s; (void)o; return PLH_E_UNKNOWN; }
static void kwin_stop(struct cap_stream *s) { (void)s; }
const struct cap_backend_ops cap_backend_kwin = { "kwin", PLH_CAP_BACKEND_KWIN, kwin_start, kwin_stop };

int cap_kwin_vout_start(const char *name, const char *desc, uint32_t w, uint32_t h, void (*lost)(void))
{
    (void)name; (void)desc; (void)w; (void)h; (void)lost;
    return PLH_E_UNKNOWN;
}
void cap_kwin_vout_stop(void) {}
int cap_kwin_vout_alive(void) { return 0; }
#endif

#ifndef PLH_HAVE_PORTAL
static int portal_start(struct cap_stream *s, const struct plh_cap_output *o) { (void)s; (void)o; return PLH_E_UNKNOWN; }
static void portal_stop(struct cap_stream *s) { (void)s; }
const struct cap_backend_ops cap_backend_portal = { "portal", PLH_CAP_BACKEND_PORTAL, portal_start, portal_stop };
#endif
