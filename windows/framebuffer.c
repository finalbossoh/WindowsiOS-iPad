/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "framebuffer.h"
#include <string.h>

int win_frame_valid(const WinRamfb *f, uint64_t base, uint64_t size) {
    if (!f || !f->width || !f->height || f->width > 4096 || f->height > 4096 ||
        (f->fourcc != WIN_RAMFB_XRGB && f->fourcc != WIN_RAMFB_XBGR) ||
        f->stride < (uint64_t)f->width * 4 || f->stride > 65536 || f->addr < base)
        return 0;
    uint64_t offset = f->addr - base,
             bytes = (uint64_t)f->stride * (f->height - 1) + (uint64_t)f->width * 4;
    return offset <= size && bytes <= size - offset && offset <= SIZE_MAX && bytes <= SIZE_MAX - offset;
}

int win_frame_blit(const WinRamfb *f, const void *ram, uint64_t base, uint64_t size, void *dst,
                   size_t capacity, size_t row_bytes) {
    if (!ram || !dst || !win_frame_valid(f, base, size))
        return 0;
    size_t packed = (size_t)f->width * 4;
    if (row_bytes < packed || row_bytes > SIZE_MAX / f->height || capacity < row_bytes * f->height)
        return 0;
    const uint8_t *src = (const uint8_t *)ram + (size_t)(f->addr - base);
    /* A packed frame is common (800x600 GOP); one memcpy also avoids a call
     * per row. Only active pixels are copied when either side has padding. */
    if (row_bytes == packed && f->stride == packed)
        memcpy(dst, src, packed * f->height);
    else
        for (uint32_t y = 0; y < f->height; y++)
            memcpy((uint8_t *)dst + (size_t)y * row_bytes, src + (size_t)y * f->stride, packed);
    return 1;
}
