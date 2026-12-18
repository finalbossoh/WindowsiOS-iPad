/* SPDX-License-Identifier: GPL-2.0-or-later */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <pthread/qos.h>

#include "virtio_gpu.h"

void hv_virtio_gpu_poll_metal(HvVirtioGpu *gpu) {
    if (!hv_virtio_gpu_has_work(gpu)) return;
    @autoreleasepool {
        hv_virtio_gpu_poll(gpu);
    }
}

void hv_virtio_gpu_destroy_metal(HvVirtioGpu *gpu) {
    @autoreleasepool {
        hv_virtio_gpu_destroy(gpu);
    }
}

struct HvGpuWorker {
    HvMachine *machine;
    HvVirtioGpu *gpu;
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int notified, stopping;
};

static void wake_renderer(void *opaque) {
    HvGpuWorker *worker = opaque;
    pthread_mutex_lock(&worker->mu);
    worker->notified = 1;
    pthread_cond_signal(&worker->cv);
    pthread_mutex_unlock(&worker->mu);
}

static void *renderer_thread(void *opaque) {
    HvGpuWorker *worker = opaque;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    int pending = 0;
    for (;;) {
        pthread_mutex_lock(&worker->mu);
        if (!worker->notified && !worker->stopping) {
            /* Some fences complete without a callback until the next poll.
               Idle polling also catches entries published without a doorbell. */
            const struct timespec interval = {0, pending ? 500000 : 5000000};
            pthread_cond_timedwait_relative_np(&worker->cv, &worker->mu, &interval);
        }
        int stop = worker->stopping;
        worker->notified = 0;
        pthread_mutex_unlock(&worker->mu);
        if (stop) break;

        hv_dev_lock(worker->machine);
        hv_virtio_gpu_poll_metal(worker->gpu);
        pending = hv_virtio_gpu_has_work(worker->gpu);
        hv_dev_unlock(worker->machine);
    }
    hv_dev_lock(worker->machine);
    hv_virtio_gpu_destroy_metal(worker->gpu);
    hv_dev_unlock(worker->machine);
    return NULL;
}

HvGpuWorker *hv_virtio_gpu_start_worker(HvMachine *machine, HvVirtioGpu *gpu) {
    if (!gpu) return NULL;
    HvGpuWorker *worker = calloc(1, sizeof *worker);
    if (!worker) return NULL;
    worker->machine = machine;
    worker->gpu = gpu;
    if (pthread_mutex_init(&worker->mu, NULL) != 0) {
        free(worker);
        return NULL;
    }
    if (pthread_cond_init(&worker->cv, NULL) != 0) {
        pthread_mutex_destroy(&worker->mu);
        free(worker);
        return NULL;
    }
    hv_virtio_gpu_set_wakeup(gpu, wake_renderer, worker);
    if (pthread_create(&worker->thread, NULL, renderer_thread, worker) != 0) {
        hv_virtio_gpu_set_wakeup(gpu, NULL, NULL);
        pthread_cond_destroy(&worker->cv);
        pthread_mutex_destroy(&worker->mu);
        free(worker);
        return NULL;
    }
    return worker;
}

void hv_virtio_gpu_stop_worker(HvGpuWorker *worker) {
    if (!worker) return;
    pthread_mutex_lock(&worker->mu);
    worker->stopping = 1;
    pthread_cond_signal(&worker->cv);
    pthread_mutex_unlock(&worker->mu);
    pthread_join(worker->thread, NULL);
    pthread_cond_destroy(&worker->cv);
    pthread_mutex_destroy(&worker->mu);
    free(worker);
}

/* Import the renderer's exported scanout into a shared Metal buffer. The
 * buffer owns the mapping for as long as the texture or GPU queue needs it. */
void *hv_metal_texture_from_fd(int fd, uint32_t width, uint32_t height,
                               uint32_t format, uint32_t stride, uint32_t offset) {
    @autoreleasepool {
        struct stat st;
        if (fd < 0) return NULL;
        BOOL bgr = format == 1 || format == 2;
        BOOL rgb = format == 67 || format == 68;
        if (fstat(fd, &st) || st.st_size <= 0 ||
            !width || !height || width > 4096 || height > 4096 ||
            (!bgr && !rgb) || stride < (uint64_t)width * 4 ||
            offset > (uint64_t)st.st_size ||
            (uint64_t)stride * height > (uint64_t)st.st_size - offset) {
            close(fd);
            return NULL;
        }

        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        MTLPixelFormat pixel = bgr ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
        NSUInteger alignment = [device minimumLinearTextureAlignmentForPixelFormat:pixel];
        size_t page = (size_t)getpagesize();
        if (!alignment || stride % alignment || offset % alignment ||
            (uint64_t)st.st_size > SIZE_MAX - (page - 1)) {
            close(fd);
            return NULL;
        }
        size_t length = ((size_t)st.st_size + page - 1) & ~(page - 1);
        if (length > device.maxBufferLength) {
            close(fd);
            return NULL;
        }
        void *bytes = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (bytes == MAP_FAILED) return NULL;

        id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:bytes
                                                       length:length
                                                      options:MTLResourceStorageModeShared
                                                  deallocator:^(void *pointer, NSUInteger mappedLength) {
            munmap(pointer, mappedLength);
        }];
        if (!buffer) {
            munmap(bytes, length);
            return NULL;
        }
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixel
                                                                                      width:width
                                                                                     height:height
                                                                                  mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> texture = [buffer newTextureWithDescriptor:desc offset:offset bytesPerRow:stride];
        return texture ? (__bridge_retained void *)texture : NULL;
    }
}

void hv_metal_texture_release(void *texture) {
    if (texture) CFRelease(texture);
}
