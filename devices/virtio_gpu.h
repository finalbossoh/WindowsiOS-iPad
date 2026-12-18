/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HENGE_VIRTIO_GPU_H
#define HENGE_VIRTIO_GPU_H
#include "../windows/framebuffer.h"
#include "../windows/gpu_backend.h"
#include "virtio.h"
#define HV_GPU_HOSTMEM_SIZE (UINT64_C(4) << 30)
typedef struct HvVirtioGpu HvVirtioGpu;
typedef struct HvGpuWorker HvGpuWorker;
typedef struct HvVirtioGpuStats {
    uint64_t control_requests, control_errors, scanout_revision;
    uint64_t submissions, submitted_bytes, readbacks;
    uint64_t context_failures, context_recoveries, deferred_attachments;
    uint32_t device_status, last_command, last_failed_command, last_error, scanout;
    uint32_t first_failed_command, first_error, first_error_context, last_error_context;
    int last_backend_error;
    unsigned pending_fences, active_contexts;
    int scanout_ready, native_texture, dedicated_worker;
} HvVirtioGpuStats;
/* Takes ownership of backend on success. Call/poll/capture under dev_mu. */
HvVirtioGpu *hv_virtio_gpu_create(HvMachine *, HvPcie *, WinGpuBackend *);
/* Check and drain device work on the renderer's owner thread with dev_mu held. */
int hv_virtio_gpu_has_work(HvVirtioGpu *);
void hv_virtio_gpu_poll(HvVirtioGpu *);
/* Drain a bounded batch; true if another queued batch can make progress now. */
int hv_virtio_gpu_poll_batch(HvVirtioGpu *, unsigned budget);
/* Installed before guest CPUs start; the callback remains valid until destroy. */
void hv_virtio_gpu_set_wakeup(HvVirtioGpu *, void (*wake)(void *), void *opaque);
void hv_virtio_gpu_reset(HvVirtioGpu *);
void hv_virtio_gpu_destroy(HvVirtioGpu *);
void hv_virtio_gpu_poll_metal(HvVirtioGpu *);
void hv_virtio_gpu_destroy_metal(HvVirtioGpu *);
/* Initialize EGL, both renderers and the PCI device on their permanent owner
   thread before the guest starts. A failed initialization leaves no device. */
HvGpuWorker *hv_virtio_gpu_create_worker(HvMachine *, HvPcie *, const char *frameworks,
                                        HvVirtioGpu **, char *error, size_t error_size);
void hv_virtio_gpu_resume_worker(HvGpuWorker *);
/* Joins the renderer thread, which destroys the GPU on its own context. */
void hv_virtio_gpu_stop_worker(HvGpuWorker *);
int hv_virtio_gpu_frame_info(HvVirtioGpu *, WinRamfb *);
/* Read under the device lock. Pending fences do not advance the scanout revision. */
void hv_virtio_gpu_revisions(const HvVirtioGpu *, uint64_t *scanout, uint64_t *cursor);
void hv_virtio_gpu_get_stats(const HvVirtioGpu *, HvVirtioGpuStats *);
int hv_virtio_gpu_frame_blit(HvVirtioGpu *, const WinRamfb *, void *, size_t, size_t);
/* Update an existing copy of this frame. Zero previous_revision or changing
 * frame identity forces a full upload. Call under the device lock. */
int hv_virtio_gpu_frame_update(HvVirtioGpu *, const WinRamfb *, uint64_t previous_frame,
                               uint64_t previous_revision, void *, size_t, size_t);
/* The visible rectangle is in pixels of the borrowed full-surface texture.
 * Retain the texture before releasing the device lock. */
void *hv_virtio_gpu_metal_texture(HvVirtioGpu *, const WinRamfb *, WinFrameRect *visible);
uint64_t hv_virtio_gpu_cursor_image_revision(const HvVirtioGpu *);
/* BGRA 64x64 cursor, and x/y/hot_x/hot_y in guest pixels. Pass NULL to omit pixels. */
int hv_virtio_gpu_cursor(HvVirtioGpu *, void *, size_t, int32_t position[4]);
#endif
