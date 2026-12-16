#ifndef WINVM_FB_DISPLAY_H
#define WINVM_FB_DISPLAY_H

#include <pthread.h>
#include <stdint.h>

#include "fw_cfg.h"
#include "machine.h"
#include "pcie.h"

typedef struct HvVirtioGpu HvVirtioGpu;

/* Linear framebuffer display supporting QEMU `ramfb` (etc/ramfb in fw_cfg, used by
   EDK2 ArmVirtQemu GOP -> winload.efi -> Windows 11 BasicDisplay.sys + DWM)
   as well as optional VBE/bochs scanout. Zero MMIO exits per pixel write! */

typedef struct HvFbDisplay {
    HvMachine *m;
    pthread_mutex_t mu;

    /* Active scanout geometry (protected by mu) */
    uint64_t fb_pa;
    const uint8_t *fb_host;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t fourcc; /* DRM fourcc, e.g. XR24 / AR24 (32-bit BGRX) */
    int active;

    /* Metal presenter handle (created lazily by fb_metal.m) */
    void *metal;
    HvVirtioGpu *gpu; /* Optional VirtIO scanout, accessed under the device lock. */
} HvFbDisplay;

HvFbDisplay *hv_fb_display_create(HvMachine *m, HvFwCfg *fw_cfg);
/* Thread-safe snapshot of current scanout pointer and dimensions; returns 0 if active, -1 if not yet set. */
int hv_fb_display_get_frame(HvFbDisplay *fb, const uint8_t **pixels, uint32_t *w, uint32_t *h, uint32_t *stride);

/* Metal presentation and screenshots (implemented in fb_metal.m). */
void hv_fb_metal_set_layer(HvFbDisplay *fb, void *ca_metal_layer);
void hv_fb_metal_stop(HvFbDisplay *fb);
uint64_t hv_fb_metal_frames(HvFbDisplay *fb);
/* The PNG writer consumes the retained snapshot, including when writing fails. */
void *hv_fb_copy_image(HvFbDisplay *fb);
int hv_fb_write_png(void *image, const char *path);

#endif
