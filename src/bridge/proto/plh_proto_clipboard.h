/*
 * plh_proto_clipboard.h — bridge service 0x05 "clipboard".
 * Included by plh_proto.h. Compiles as C11 native and mingw-w64 (fixed sizes, little-endian).
 *
 * Event-driven bidirectional clipboard sync between the Wine prefix (plh-clipsync.exe)
 * and the Linux Wayland/KDE desktop inside plh-bridge.
 */
#ifndef PLH_PROTO_CLIPBOARD_H
#define PLH_PROTO_CLIPBOARD_H

#include <stdint.h>

enum plh_msg_type_clipboard {
    PLH_MSG_CLIP_SET       = 0x0501, /* C->D plh_clip_hdr + payload; reply empty if seq != 0 */
    PLH_MSG_CLIP_EVENT     = 0x0502, /* D->C event plh_clip_hdr + payload */
    PLH_MSG_CLIP_SUBSCRIBE = 0x0503, /* C->D empty; reply empty (enables PLH_MSG_CLIP_EVENT) */
};

enum plh_clip_format {
    PLH_CLIP_FMT_TEXT = 1, /* UTF-8 text (not NUL-terminated) */
    PLH_CLIP_FMT_PNG  = 2, /* image/png bytes */
    PLH_CLIP_FMT_DIB  = 3, /* Windows CF_DIB (BITMAPINFOHEADER + pixels, BMP without 14-byte file header) */
};

/* Maximum inline clipboard payload inside a bridge message. */
#define PLH_CLIP_MAX_DATA (PLH_MAX_PAYLOAD - 64u)

struct plh_clip_hdr {
    uint32_t format;   /* enum plh_clip_format */
    uint32_t size;     /* payload bytes following this header */
    uint32_t seq;      /* monotonic sequence counter */
    uint32_t flags;    /* reserved, 0 */
};
PLH_STATIC_ASSERT(sizeof(struct plh_clip_hdr) == 16, "clip_hdr");

#endif /* PLH_PROTO_CLIPBOARD_H */
