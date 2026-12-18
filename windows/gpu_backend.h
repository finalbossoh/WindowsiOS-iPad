/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef WIN_GPU_BACKEND_H
#define WIN_GPU_BACKEND_H
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

typedef struct {
    uint32_t x, y, z, w, h, d;
} WinGpuBox;
typedef void (*WinGpuFenceDone)(void *cookie, uint32_t context, uint32_t ring, uint64_t fence);
typedef struct {
    uint32_t id, version, size;
} WinGpuCapset;
/* ctx0's virgl fence interface has a 32-bit ID. Keep its tokens separate
   from the 64-bit per-context fence IDs used by the desktop and Neptune. */
#define WIN_GPU_LEGACY_TOKEN (UINT64_C(1) << 63)
/* Renderer boundary. The device validates the VirtIO transport; Neptune
 * validates and executes the Direct3D wire protocol in its render worker. */
typedef struct WinGpuBackend {
    void *opaque;
    uint32_t capset, cap_version, cap_size;
    WinGpuCapset capsets[3];
    uint32_t num_capsets;
    void (*caps)(void *, uint32_t, uint32_t, void *);
    void (*set_fence_callback)(void *, WinGpuFenceDone, void *);
    int (*context_create)(void *, uint32_t, uint32_t, const char *, uint32_t);
    void (*context_destroy)(void *, uint32_t);
    int (*blob_create)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t, uint64_t,
                       const struct iovec *, uint32_t);
    int (*resource_create)(void *, const uint32_t description[11]);
    void (*resource_unref)(void *, uint32_t);
    int (*attach)(void *, uint32_t, struct iovec *, uint32_t);
    void (*detach)(void *, uint32_t);
    void (*context_resource)(void *, uint32_t, uint32_t, int);
    int (*submit)(void *, uint32_t, void *, uint32_t);
    int (*fence)(void *, uint32_t, uint32_t, uint64_t);
    int (*map)(void *, uint32_t, void **, uint64_t *, uint32_t *);
    void (*unmap)(void *, uint32_t);
    int (*transfer)(void *, uint32_t, uint32_t, int, uint32_t, uint32_t, uint32_t, WinGpuBox *,
                    uint64_t);
    void *(*texture)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*release_texture)(void *, void *);
    int (*readback)(void *, uint32_t, uint32_t, uint32_t, uint32_t, void *);
    void (*poll)(void *);
    void (*reset)(void *);
    void (*destroy)(void *);
} WinGpuBackend;

int win_gpu_backend_open(WinGpuBackend *backend, const char *frameworks, char *error, size_t capacity);
#endif
