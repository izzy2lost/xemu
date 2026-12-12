#ifndef HAKUX_HLE_PB_FABLE_FOG_H
#define HAKUX_HLE_PB_FABLE_FOG_H

#include "hw/xbox/hle/tex/xdk_res.h"
#include <string.h>

/* From BoxForever 3.1.2. Fable: The Lost Chapters supplies an opaque 64x64x32 DXT3 fog volume in a
 * 64x64x64 DXT1 allocation. Both layouts occupy the same number of bytes. */
static inline bool pb_fable_fog_dxt3(uint32_t title, const HleResDesc *d,
                                     const HleResInfo *ri, const uint8_t *src)
{
    const uint32_t size = 64 * 64 * 64 / 2;
    if (title != 0x4D5300D1u || d->kind != HLE_RK_VOLUME || d->fmt != HLE_XFMT_DXT1 ||
        d->w != 64 || d->h != 64 || d->d != 64 || d->border ||
        ri->levels != 1 || ri->bytes < size || !src) {
        return false;
    }

    static const uint8_t opaque[8] = { 255, 255, 255, 255, 255, 255, 255, 255 };
    bool colour = false;
    for (uint32_t off = 0; off < size; off += 16) {
        if (memcmp(src + off, opaque, sizeof(opaque)) != 0) {
            return false;
        }
        colour |= memcmp(src + off + 8, opaque, sizeof(opaque)) != 0;
    }
    return colour;
}

#endif
