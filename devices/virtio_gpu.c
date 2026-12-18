/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "virtio_gpu.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_RES 1024
#define RESOURCE_BUCKETS (MAX_RES * 2)
#define MAX_CTX 256
#define MAX_PENDING 512
#define FENCE_BUCKETS (MAX_PENDING * 2)
#define MAX_COMMAND (16u << 20)
#define COMMAND_CACHE_LIMIT (1u << 20)
#define QUEUE_BATCH 64
#define MAX_BACKING 65536
#define SCANOUT_HISTORY 16
#define SCANOUT_PRESENTER_WINDOW_NS UINT64_C(16000000)
#define MAX_GPU_BYTES (UINT64_C(2) << 30)
#define OK 0x1100u
#define BAD 0x1200u
#define OOM 0x1201u
#define BAD_SCANOUT 0x1202u
#define BAD_RESOURCE 0x1203u
#define BAD_CONTEXT 0x1204u
#define BAD_PARAMETER 0x1205u

typedef struct Resource {
    uint32_t id, format, width, height, blob, flags, mem, owner;
    uint64_t size, map_offset, map_size, backing_size;
    void *pixels, *map;
    struct iovec *iov;
    uint32_t niov;
    struct Resource *next;
} Resource;
typedef struct GpuContext {
    uint32_t id, capset;
    unsigned active, attempts;
    /* WDDM can attach allocations before its shadow context is initialized.
       Resolve those attachments once the context's API is known. */
    uint64_t deferred[MAX_RES / 64];
} GpuContext;
typedef struct Pending {
    struct Pending *next;
    struct Pending *hash_next;
    uint64_t token;
    uint32_t context, ring;
    int done;
    int publish;
    int reply;
    uint8_t response[24];
    HvVirtqElem elem[];
} Pending;
struct HvVirtioGpu {
    HvVirtio vio;
    WinGpuBackend backend;
    uint64_t (*transport_read)(HvPciDev *, int, uint64_t, unsigned);
    void (*transport_write)(HvPciDev *, int, uint64_t, uint64_t, unsigned);
    Resource resources[MAX_RES], *free_resources;
    Resource *resource_buckets[RESOURCE_BUCKETS];
    Resource *mappings[MAX_RES], *last_map;
    unsigned mapping_count;
    GpuContext contexts[MAX_CTX];
    uint64_t allocated, next_fence;
    uint32_t next_legacy_fence;
    uint64_t control_requests;
    uint64_t control_errors;
    uint64_t submissions, submitted_bytes, readbacks;
    uint64_t context_failures, context_recoveries, deferred_attachments;
    void (*wake)(void *);
    void *wake_opaque;
    unsigned interrupt_pending;
    uint32_t last_command;
    uint32_t last_failed_command, last_error;
    uint32_t first_failed_command, first_error, first_error_context, last_error_context;
    int last_backend_error;
    uint8_t *command_buffer;
    size_t command_buffer_size;
    pthread_mutex_t fence_mu;
    Pending *pending, *pending_tail;
    Pending *fence_buckets[FENCE_BUCKETS];
    unsigned pending_count, completed_count;
    uint32_t scanout, x, y, width, height, stride, offset, generation;
    uint64_t publish_fence;
    uint64_t scanout_present_until;
    uint64_t scanout_revision, cursor_revision, cursor_image_revision;
    WinFrameRect scanout_damage[SCANOUT_HISTORY];
    int frame_ready;
    int scanout_dirty;
    int readback_pending;
    int reset_pending;
    void *texture;
    uint32_t cursor_id, cursor_x, cursor_y, hot_x, hot_y;
};
static uint32_t u32(const void *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint64_t u64(const void *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
static void w32(void *p, uint32_t v) { memcpy(p, &v, 4); }
static void record_error(HvVirtioGpu *g, uint32_t command, uint32_t ctx, uint32_t status) {
    if (!g->control_errors) {
        g->first_failed_command = command;
        g->first_error = status;
        g->first_error_context = ctx;
    }
    g->control_errors++;
    g->last_failed_command = command;
    g->last_error = status;
    g->last_error_context = ctx;
}
static unsigned resource_bucket(uint32_t id) {
    uint32_t hash = (id ^ (id >> 16)) * UINT32_C(0x9e3779b9);
    return (hash ^ (hash >> 16)) & (RESOURCE_BUCKETS - 1);
}
static Resource *resource(HvVirtioGpu *g, uint32_t id) {
    for (Resource *r = g->resource_buckets[resource_bucket(id)]; r; r = r->next)
        if (r->id == id) return r;
    return NULL;
}
static GpuContext *context_record(HvVirtioGpu *g, uint32_t id, int create) {
    if (!id) return NULL;
    GpuContext *preferred = &g->contexts[id % MAX_CTX];
    if (preferred->id == id) return preferred;
    GpuContext *empty = preferred->id ? NULL : preferred;
    for (unsigned i = 0; i < MAX_CTX; i++) {
        GpuContext *c = &g->contexts[i];
        if (c->id == id) return c;
        if (!empty && !c->id) empty = c;
    }
    if (!create || !empty) return NULL;
    empty->id = id;
    return empty;
}
static int context(HvVirtioGpu *g, uint32_t id) {
    GpuContext *c = context_record(g, id, 0);
    return c && c->active;
}
static uint32_t fourcc(uint32_t format) {
    if (format == 1 || format == 2)
        return WIN_RAMFB_XRGB;
    if (format == 67 || format == 68)
        return WIN_RAMFB_XBGR;
    return 0;
}
static WinGpuCapset *capset(HvVirtioGpu *g, uint32_t id) {
    for (unsigned i = 0; i < g->backend.num_capsets; i++)
        if (g->backend.capsets[i].id == id)
            return &g->backend.capsets[i];
    return NULL;
}
static uint32_t shadow_capset(HvVirtioGpu *g) {
    if (capset(g, 2)) return 2;
    return capset(g, 1) ? 1 : 0;
}
static uint32_t start_context(HvVirtioGpu *g, GpuContext *c, uint32_t api,
                              const char *name, uint32_t name_len, int recovered) {
    if (!capset(g, api)) return BAD_PARAMETER;
    if (c->active) return c->capset == api ? OK : BAD_CONTEXT;
    c->capset = api;
    c->attempts++;
    int result = g->backend.context_create(g->backend.opaque, c->id, api, name, name_len);
    if (result) {
        g->context_failures++;
        g->last_backend_error = result;
        return BAD;
    }
    c->active = 1;
    if (recovered) g->context_recoveries++;
    for (unsigned word = 0; word < MAX_RES / 64; word++) {
        uint64_t bits = c->deferred[word];
        c->deferred[word] = 0;
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            Resource *r = &g->resources[word * 64 + bit];
            if (r->id && r->blob) {
                g->backend.context_resource(g->backend.opaque, c->id, r->id, 1);
                if (!r->owner) r->owner = c->id;
            }
        }
    }
    return OK;
}
/* Retry an explicitly requested context once. Infer VirGL only for typed
   VirGL resources or a complete, recognizable WDDM desktop command stream. */
static uint32_t assure_context(HvVirtioGpu *g, uint32_t id, int shadow) {
    GpuContext *c = context_record(g, id, shadow);
    if (!c) return BAD_CONTEXT;
    if (c->active) return OK;
    if (c->attempts >= 2) return BAD_CONTEXT;
    uint32_t api = c->capset ? c->capset : shadow ? shadow_capset(g) : 0;
    if (!api) return BAD_CONTEXT;
    const char name[] = "winios-shadow";
    return start_context(g, c, api, name, sizeof name - 1, 1);
}

/* These two VirGL packets are the shadow-to-primary paths emitted by the
   Windows WDDM kernel driver. Validate complete packets and real resources
   before using them to identify an otherwise unknown graphics context. */
static int desktop_stream(HvVirtioGpu *g, const uint8_t *data, uint32_t bytes, uint32_t *destination) {
    *destination = 0;
    if (!bytes || bytes % 4) return 0;
    for (uint32_t at = 0; at < bytes;) {
        uint32_t header = u32(data + at), words = header >> 16;
        uint32_t len = (words + 1) * 4;
        if (len > bytes - at) return 0;
        Resource *dst = NULL;
        if ((header & 0xffff) == 17 && words == 13) {
            dst = resource(g, u32(data + at + 4));
            Resource *src = resource(g, u32(data + at + 24));
            if (!src || !src->blob || !dst || !dst->blob) return 0;
            if (dst->id == g->scanout) *destination = dst->id;
        } else if ((header & 0xffff) == 49 && words == 10) {
            dst = resource(g, u32(data + at + 4));
            if (!dst || dst->blob != 1) return 0;
        } else return 0;
        at += len;
    }
    return 1;
}
static void clear_scanout(HvVirtioGpu *g) {
    if (g->texture)
        g->backend.release_texture(g->backend.opaque, g->texture);
    g->texture = NULL;
    g->scanout = 0;
    g->frame_ready = 0;
    g->readback_pending = 0;
    g->publish_fence = 0;
    g->scanout_dirty = 0;
    g->scanout_present_until = 0;
    g->generation++;
}

static WinFrameRect full_scanout(const HvVirtioGpu *g) {
    return (WinFrameRect){.width = g->width, .height = g->height};
}

static uint64_t monotonic_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

static void publish_scanout(HvVirtioGpu *g, WinFrameRect damage) {
    g->frame_ready = 1;
    g->publish_fence = 0;
    g->scanout_revision++;
    g->scanout_damage[g->scanout_revision % SCANOUT_HISTORY] = damage.width ? damage : full_scanout(g);
    /* Give the Metal presenter a chance to consume a completed texture even
     * when the compositor has already queued another unfenced refresh. */
    uint64_t now = g->scanout_dirty && g->texture ? monotonic_ns() : 0;
    g->scanout_present_until = now ? now + SCANOUT_PRESENTER_WINDOW_NS : 0;
}

static void update_scanout(HvVirtioGpu *g, WinFrameRect damage) {
    Resource *r = resource(g, g->scanout);
    g->publish_fence = 0;
    if (r && r->blob == 2 && !g->texture && r->pixels) {
        g->readback_pending = 1;
        return;
    }
    publish_scanout(g, damage);
}

static void readback_scanout(HvVirtioGpu *g) {
    if (!g->readback_pending || g->publish_fence) return;
    g->readback_pending = 0;
    Resource *r = resource(g, g->scanout);
    if (g->backend.readback(g->backend.opaque, r->id, r->width, r->height, r->width * 4, r->pixels)) {
        record_error(g, 0x104, r->owner, BAD); /* scanout readback after a host fence */
        return;
    }
    g->readbacks++;
    publish_scanout(g, (WinFrameRect){0});
}
/* The mappings are sorted by offset and do not overlap. */
static unsigned mapping_after(const HvVirtioGpu *g, uint64_t offset) {
    unsigned lo = 0, hi = g->mapping_count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (g->mappings[mid]->map_offset > offset) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

static void unmap(HvVirtioGpu *g, Resource *r) {
    if (r->map) {
        unsigned pos = mapping_after(g, r->map_offset) - 1;
        g->mapping_count--;
        memmove(&g->mappings[pos], &g->mappings[pos + 1],
                (g->mapping_count - pos) * sizeof *g->mappings);
        g->backend.unmap(g->backend.opaque, r->id);
        r->map = NULL;
        r->map_size = 0;
    }
    if (g->last_map == r)
        g->last_map = NULL;
}
static void unref(HvVirtioGpu *g, Resource *r) {
    if (g->scanout == r->id)
        clear_scanout(g);
    if (g->cursor_id == r->id) {
        g->cursor_id = 0;
        g->cursor_revision++;
        g->cursor_image_revision++;
    }
    if (r->blob) {
        unmap(g, r);
        g->backend.resource_unref(g->backend.opaque, r->id);
    }
    unsigned slot = (unsigned)(r - g->resources);
    for (unsigned i = 0; i < MAX_CTX; i++)
        if (g->contexts[i].id && !g->contexts[i].active)
            g->contexts[i].deferred[slot / 64] &= ~(UINT64_C(1) << (slot % 64));
    free(r->pixels);
    free(r->iov);
    g->allocated -= r->size;
    Resource **link = &g->resource_buckets[resource_bucket(r->id)];
    while (*link != r) link = &(*link)->next;
    *link = r->next;
    *r = (Resource){.next = g->free_resources};
    g->free_resources = r;
}
static Resource *new_resource(HvVirtioGpu *g, uint32_t id, uint64_t size) {
    if (!g->free_resources || !id || resource(g, id) || !size || size > MAX_GPU_BYTES || size > SIZE_MAX ||
        size > MAX_GPU_BYTES - g->allocated)
        return NULL;
    Resource *r = g->free_resources;
    g->free_resources = r->next;
    unsigned bucket = resource_bucket(id);
    r->next = g->resource_buckets[bucket];
    g->resource_buckets[bucket] = r;
    r->id = id;
    r->size = size;
    g->allocated += size;
    return r;
}
static struct iovec *backing(HvVirtioGpu *g, const uint8_t *p, size_t bytes, uint32_t count,
                             uint64_t *total) {
    *total = 0;
    if (!count || count > MAX_BACKING || (uint64_t)count * 16 > bytes)
        return NULL;
    struct iovec *iov = calloc(count, sizeof *iov);
    if (!iov)
        return NULL;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t addr = u64(p + i * 16);
        uint32_t len = u32(p + i * 16 + 8);
        void *host = len ? hv_phys_ptr(g->vio.m, addr, len) : NULL;
        if (!host || len > MAX_GPU_BYTES || *total > MAX_GPU_BYTES - len) {
            free(iov);
            return NULL;
        }
        iov[i] = (struct iovec){.iov_base = host, .iov_len = len};
        *total += len;
    }
    return iov;
}
/* Rows can begin thousands of iovecs into a framebuffer. Advance a single
 * cursor through both pixels and row padding. The caller checks the complete
 * source span before we write a pixel. */
static void transfer_2d(Resource *r, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint64_t offset) {
    size_t row_bytes = (size_t)r->width * 4;
    size_t copy_bytes = (size_t)w * 4;
    size_t gap = row_bytes - copy_bytes;
    uint8_t *dst = (uint8_t *)r->pixels + (size_t)y * row_bytes + (size_t)x * 4;
    const struct iovec *seg = r->iov;
    if (!gap) {
        copy_bytes *= h;
        h = 1;
    }
    for (uint32_t row = 0; row < h; row++) {
        while (offset >= seg->iov_len) {
            offset -= seg->iov_len;
            seg++;
        }
        size_t left = copy_bytes;
        while (left) {
            size_t chunk = seg->iov_len - (size_t)offset;
            if (chunk > left) chunk = left;
            memcpy(dst, (const uint8_t *)seg->iov_base + (size_t)offset, chunk);
            left -= chunk;
            dst += chunk;
            offset += chunk;
            if (left) {
                seg++;
                offset = 0;
            }
        }
        if (row + 1 < h) dst += gap;
        offset += gap;
    }
}
static void complete(HvVirtioGpu *g, const HvVirtqElem *e, const void *data, uint32_t bytes) {
    uint32_t wrote = hv_virtq_write(&g->vio, e, 0, data, bytes);
    for (int i = 0; i < e->nseg; i++)
        if (e->seg[i].write)
            hv_dma_written(g->vio.m, e->seg[i].addr, e->seg[i].len);
    hv_virtq_push(&g->vio, 0, e, wrote);
    g->interrupt_pending |= 1u;
}
static void fence_done(void *cookie, uint32_t ctx, uint32_t ring, uint64_t token) {
    HvVirtioGpu *g = cookie;
    HvMachine *m = g->vio.m;
    int completed = 0;
    pthread_mutex_lock(&g->fence_mu);
    for (Pending *p = g->fence_buckets[token & (FENCE_BUCKETS - 1)]; p; p = p->hash_next)
        if (p->token == token && p->context == ctx && p->ring == ring) {
            completed = !p->done;
            if (completed) {
                p->done = 1;
                g->completed_count++;
            }
            break;
        }
    pthread_mutex_unlock(&g->fence_mu);
    if (completed) {
        if (g->wake) g->wake(g->wake_opaque);
        else if (hv_self != m->cpu) hv_machine_wake(m);
    }
}
static void retire(HvVirtioGpu *g) {
    pthread_mutex_lock(&g->fence_mu);
    if (!g->completed_count) {
        pthread_mutex_unlock(&g->fence_mu);
        return;
    }
    Pending *ready = NULL, **ready_tail = &ready;
    g->pending_tail = NULL;
    Pending **link = &g->pending;
    while (*link) {
        Pending *p = *link;
        if (!p->done) {
            g->pending_tail = p;
            link = &p->next;
            continue;
        }
        *link = p->next;
        g->pending_count--;
        g->completed_count--;
        Pending **bucket = &g->fence_buckets[p->token & (FENCE_BUCKETS - 1)];
        while (*bucket != p) bucket = &(*bucket)->hash_next;
        *bucket = p->hash_next;
        if (p->publish && p->token == g->publish_fence) {
            if (u32(p->response) == OK)
                update_scanout(g, (WinFrameRect){0});
            else
                g->publish_fence = 0;
        }
        *ready_tail = p;
        ready_tail = &p->next;
    }
    *ready_tail = NULL;
    pthread_mutex_unlock(&g->fence_mu);
    /* Guest completions do not need the renderer callback mutex. */
    while (ready) {
        Pending *next = ready->next;
        if (ready->reply) complete(g, ready->elem, ready->response, 24);
        free(ready);
        ready = next;
    }
}
static int defer_fence(HvVirtioGpu *g, const HvVirtqElem *e, const uint8_t *response, uint32_t ctx,
                       uint32_t ring, int publish) {
    if (g->pending_count >= MAX_PENDING)
        return -1;
    Pending *p = calloc(1, sizeof *p + (e ? sizeof *e : 0));
    if (!p)
        return -1;
    if (e) {
        p->reply = 1;
        p->elem->head = e->head;
        p->elem->nseg = e->nseg;
        memcpy(p->elem->seg, e->seg, (size_t)e->nseg * sizeof *e->seg);
        memcpy(p->response, response, 24);
    } else {
        w32(p->response, OK);
    }
    p->context = ctx;
    p->ring = ring;
    if (ctx) p->token = ++g->next_fence;
    else {
        if (!++g->next_legacy_fence) ++g->next_legacy_fence;
        p->token = WIN_GPU_LEGACY_TOKEN | g->next_legacy_fence;
    }
    p->publish = publish;
    if (publish) {
        Resource *r = resource(g, g->scanout);
        /* A CPU readback from the preceding fence remains usable while the
         * renderer prepares the next image. Shared renderer textures may be
         * sampled only after completion of the new presentation fence. */
        if (!r || r->blob != 2 || g->texture || !r->pixels) g->frame_ready = 0;
        g->publish_fence = p->token;
    }
    pthread_mutex_lock(&g->fence_mu);
    if (g->pending_tail)
        g->pending_tail->next = p;
    else
        g->pending = p;
    g->pending_tail = p;
    g->pending_count++;
    uint32_t bucket = p->token & (FENCE_BUCKETS - 1);
    p->hash_next = g->fence_buckets[bucket];
    g->fence_buckets[bucket] = p;
    pthread_mutex_unlock(&g->fence_mu);
    int result = g->backend.fence(g->backend.opaque, ctx, ring, p->token);
    if (result) {
        record_error(g, e ? g->last_command : 0x104, ctx, BAD);
        g->last_backend_error = result;
        pthread_mutex_lock(&g->fence_mu);
        w32(p->response, BAD);
        if (!p->done) {
            p->done = 1;
            g->completed_count++;
        }
        pthread_mutex_unlock(&g->fence_mu);
    }
    return 0;
}

static void schedule_scanout_fence(HvVirtioGpu *g) {
    if (!g->scanout_dirty || g->publish_fence) return;
    if (g->scanout_present_until) {
        uint64_t now = monotonic_ns();
        if (now && now < g->scanout_present_until) return;
    }
    Resource *r = resource(g, g->scanout);
    if (r && (r->blob == 2 || context(g, r->owner))) {
        uint32_t owner = context(g, r->owner) ? r->owner : 0;
        if (defer_fence(g, NULL, NULL, owner, 0, 1)) return;
    } else if (r) {
        update_scanout(g, (WinFrameRect){0});
    }
    g->scanout_dirty = 0;
    g->scanout_present_until = 0;
}
static void edid(uint8_t *p) {
    memset(p, 0, 128);
    const uint8_t magic[] = {0, 255, 255, 255, 255, 255, 255, 0};
    memcpy(p, magic, 8);
    p[8] = 0x21;
    p[9] = 0xc7;
    p[10] = 1;
    p[16] = 1;
    p[17] = 36;
    p[18] = 1;
    p[19] = 4;
    p[20] = 0x80;
    p[23] = 120;
    p[24] = 0x0a;
    memset(p + 38, 1, 16);
    const uint8_t mode[] = {1,    0x1d, 0, 0x72, 0x51, 0xd0, 0x1e, 0x20, 0x6e,
                            0x28, 0x55, 0, 0,    0,    0,    0,    0,    0x1e};
    memcpy(p + 54, mode, 18);
    p[75] = 0xfc;
    memcpy(p + 77, "Henge Win GPU", 13);
    unsigned sum = 0;
    for (unsigned i = 0; i < 127; i++)
        sum += p[i];
    p[127] = (uint8_t)(0 - sum);
}
static uint32_t command(HvVirtioGpu *g, const uint8_t *p, size_t n, uint8_t *out, uint32_t *out_size,
                        int *scanout_changed, WinFrameRect *damage) {
    uint32_t op = u32(p), ctx = u32(p + 16);
    Resource *r = NULL;
    uint32_t a = n >= 28 ? u32(p + 24) : 0, b = n >= 32 ? u32(p + 28) : 0;
    *out_size = 24;
#define NEED(bytes)                                                                                    \
    do {                                                                                               \
        if (n < (bytes))                                                                               \
            return BAD_PARAMETER;                                                                      \
    } while (0)
#define RES(id)                                                                                        \
    do {                                                                                               \
        r = resource(g, id);                                                                           \
        if (!r)                                                                                        \
            return BAD_RESOURCE;                                                                       \
    } while (0)
    switch (op) {
    case 0x100:
        memset(out + 24, 0, 16 * 24);
        w32(out + 32, 1280);
        w32(out + 36, 720);
        w32(out + 40, 1);
        *out_size = 24 + 16 * 24;
        return 0x1101;
    case 0x101: {
        NEED(40);
        uint32_t w = u32(p + 32), h = u32(p + 36);
        if (!a || resource(g, a) || !fourcc(b) || !w || !h || w > 4096 || h > 4096)
            return BAD_PARAMETER;
        r = new_resource(g, a, (uint64_t)w * h * 4);
        if (!r)
            return OOM;
        r->pixels = calloc(1, (size_t)r->size);
        if (!r->pixels) {
            unref(g, r);
            return OOM;
        }
        r->format = b;
        r->width = w;
        r->height = h;
        return OK;
    }
    case 0x102:
        NEED(32);
        RES(a);
        unref(g, r);
        return OK;
    case 0x103: {
        NEED(48);
        uint32_t id = u32(p + 44), x = a, y = b, w = u32(p + 32), h = u32(p + 36);
        if (u32(p + 40))
            return BAD_SCANOUT;
        if (!id) {
            clear_scanout(g);
            return OK;
        }
        RES(id);
        if (r->blob == 1 || !w || !h || w > 4096 || h > 4096 || x > r->width || w > r->width - x ||
            y > r->height || h > r->height - y || !fourcc(r->format))
            return BAD_PARAMETER;
        void *texture = NULL;
        if (r->blob == 2) {
            texture = g->backend.texture(g->backend.opaque, id, r->width, r->height,
                                         r->format, r->width * 4, 0);
            if (!texture) {
                if (!r->pixels)
                    r->pixels = malloc((size_t)r->size);
                if (!r->pixels)
                    return OOM;
            }
        }
        clear_scanout(g);
        g->texture = texture;
        g->scanout = id;
        g->x = x;
        g->y = y;
        g->width = w;
        g->height = h;
        g->stride = r->width * 4;
        g->offset = 0;
        *scanout_changed = 1;
        return OK;
    }
    case 0x104:
        NEED(48);
        RES(u32(p + 40));
        /* 2D pixels are published by TRANSFER_TO_HOST_2D. The duplicate
           RESOURCE_FLUSH is still acknowledged. Renderer surfaces need a fence. */
        *scanout_changed = r->blob && r->id == g->scanout;
        return OK;
    case 0x105: {
        NEED(56);
        RES(u32(p + 48));
        uint32_t w = u32(p + 32), h = u32(p + 36);
        uint64_t off = u64(p + 40);
        if (r->blob == 1 || a > r->width || w > r->width - a || b > r->height || h > r->height - b)
            return BAD_PARAMETER;
        if (!w || !h) return OK;
        if (r->blob == 2) {
            WinGpuBox box = {a, b, 0, w, h, 1};
            if (g->backend.transfer(g->backend.opaque, r->id, 0, 0, 0, 0, 0, &box, off))
                return BAD;
            if (r->id == g->scanout) {
                r->owner = 0;
                *scanout_changed = 1;
            }
            return OK;
        }
        uint64_t span = ((uint64_t)(h - 1) * r->width + w) * 4;
        if (off > r->backing_size || span > r->backing_size - off)
            return BAD_PARAMETER;
        transfer_2d(r, a, b, w, h, off);
        if (r->id == g->scanout) {
            uint32_t left = a > g->x ? a : g->x;
            uint32_t top = b > g->y ? b : g->y;
            uint32_t right = a + w < g->x + g->width ? a + w : g->x + g->width;
            uint32_t bottom = b + h < g->y + g->height ? b + h : g->y + g->height;
            if (right > left && bottom > top) {
                *scanout_changed = 1;
                *damage = (WinFrameRect){left - g->x, top - g->y, right - left, bottom - top};
            }
        }
        if (r->id == g->cursor_id) {
            g->cursor_revision++;
            g->cursor_image_revision++;
        }
        return OK;
    }
    case 0x106: {
        NEED(32);
        RES(a);
        if (r->iov)
            return BAD_PARAMETER;
        uint64_t total;
        struct iovec *iov = backing(g, p + 32, n - 32, b, &total);
        if (!iov || (!r->blob && total < r->size)) {
            free(iov);
            return BAD_PARAMETER;
        }
        if (r->blob && g->backend.attach(g->backend.opaque, a, iov, b)) {
            free(iov);
            return BAD;
        }
        r->iov = iov;
        r->niov = b;
        r->backing_size = total;
        return OK;
    }
    case 0x107:
        NEED(32);
        RES(a);
        if (r->blob)
            g->backend.detach(g->backend.opaque, a);
        free(r->iov);
        r->iov = NULL;
        r->niov = 0;
        r->backing_size = 0;
        return OK;
    case 0x108:
        NEED(32);
        if (a >= g->backend.num_capsets)
            return BAD_PARAMETER;
        {
            WinGpuCapset *c = &g->backend.capsets[a];
            w32(out + 24, c->id);
            w32(out + 28, c->version);
            w32(out + 32, c->size);
        }
        w32(out + 36, 0);
        *out_size = 40;
        return 0x1102;
    case 0x109:
        NEED(32);
        {
            WinGpuCapset *c = capset(g, a);
            if (!c || b > c->version)
                return BAD_PARAMETER;
            memset(out + 24, 0, c->size);
            g->backend.caps(g->backend.opaque, a, b, out + 24);
            *out_size = 24 + c->size;
        }
        return 0x1103;
    case 0x10a:
        NEED(32);
        if (a)
            return BAD_SCANOUT;
        w32(out + 24, 128);
        w32(out + 28, 0);
        memset(out + 32, 0, 1024);
        edid(out + 32);
        *out_size = 1056;
        return 0x1104;
    case 0x10c: {
        NEED(56);
        uint32_t flags = u32(p + 32), count = u32(p + 36);
        uint64_t size = u64(p + 48), total = 0;
        if (!a || resource(g, a) || b < 1 || b > 3 || (flags & ~7u))
            return BAD_PARAMETER;
        if (b != 1 && assure_context(g, ctx, 0) != OK) return BAD_CONTEXT;
        struct iovec *iov = count ? backing(g, p + 56, n - 56, count, &total) : NULL;
        if ((count && !iov) || ((b == 1 || b == 3) && total < size)) {
            free(iov);
            return BAD_PARAMETER;
        }
        r = new_resource(g, a, size);
        if (!r) {
            free(iov);
            return OOM;
        }
        if (g->backend.blob_create(g->backend.opaque, a, ctx, b, flags, u64(p + 40), size, iov,
                                   count)) {
            free(iov);
            unref(g, r);
            return BAD;
        }
        r->blob = 1;
        r->flags = flags;
        r->mem = b;
        r->owner = ctx;
        r->iov = iov;
        r->niov = count;
        return OK;
    }
    case 0x10d: {
        NEED(96);
        if (u32(p + 40))
            return BAD_SCANOUT;
        uint32_t id = u32(p + 44), w = u32(p + 48), h = u32(p + 52), fmt = u32(p + 56),
                 stride = u32(p + 64), offset = u32(p + 80);
        uint32_t visible_w = u32(p + 32), visible_h = u32(p + 36);
        if (!id) {
            clear_scanout(g);
            return OK;
        }
        RES(id);
        if (r->blob != 1 || !w || !h || w > 4096 || h > 4096 || !fourcc(fmt) ||
            stride < (uint64_t)w * 4 || stride > 65536 || offset > r->size ||
            (uint64_t)stride * h > r->size - offset ||
            !visible_w || !visible_h || a >= w || b >= h || visible_w > w - a || visible_h > h - b)
            return BAD_PARAMETER;
        int same_surface = g->scanout == id && r->width == w && r->height == h &&
                           g->stride == stride && g->offset == offset && r->format == fmt;
        if (same_surface && g->width == visible_w && g->height == visible_h &&
            g->x == a && g->y == b && (g->texture || r->map)) {
            *scanout_changed = 1;
            return OK;
        }
        /* Metal requires aligned texture offsets. Import the full surface once
         * and crop it during presentation, including arbitrary pixel offsets. */
        void *texture = NULL;
        if (same_surface && g->texture) {
            texture = g->texture;
            g->texture = NULL; /* Keep the import across crop changes. */
        } else {
            texture = g->backend.texture(g->backend.opaque, id, w, h, fmt, stride, offset);
        }
        if (!texture && !r->map)
            return BAD_RESOURCE;
        clear_scanout(g);
        g->texture = texture;
        g->scanout = id;
        g->width = visible_w;
        g->height = visible_h;
        g->x = a;
        g->y = b;
        g->stride = stride;
        g->offset = offset;
        r->width = w;
        r->height = h;
        r->format = fmt;
        *scanout_changed = 1;
        return OK;
    }
    case 0x200: {
        NEED(96);
        uint32_t api = b ? b : shadow_capset(g);
        if (!ctx || a > 64 || !capset(g, api))
            return BAD_PARAMETER;
        GpuContext *c = context_record(g, ctx, 1);
        return c ? start_context(g, c, api, (const char *)p + 32, a, 0) : OOM;
    }
    case 0x201: {
        GpuContext *c = context_record(g, ctx, 0);
        if (!c) return BAD_CONTEXT;
        if (c->active) g->backend.context_destroy(g->backend.opaque, ctx);
        pthread_mutex_lock(&g->fence_mu);
        for (Pending *q = g->pending; q; q = q->next)
            if (q->context == ctx) {
                w32(q->response, BAD_CONTEXT);
                if (!q->done) {
                    q->done = 1;
                    g->completed_count++;
                }
            }
        pthread_mutex_unlock(&g->fence_mu);
        memset(c, 0, sizeof *c);
        return OK;
    }
    case 0x202:
    case 0x203: {
        NEED(32);
        RES(a);
        if (!r->blob) return BAD_RESOURCE;
        GpuContext *c = context_record(g, ctx, op == 0x202);
        if (!c) return BAD_CONTEXT;
        if (!c->active) {
            unsigned slot = (unsigned)(r - g->resources);
            uint64_t mask = UINT64_C(1) << (slot % 64);
            if (op == 0x203) {
                c->deferred[slot / 64] &= ~mask;
                return OK;
            }
            if (c->capset) {
                uint32_t status = assure_context(g, ctx, 0);
                if (status != OK) return status;
            } else {
                if (!(c->deferred[slot / 64] & mask)) g->deferred_attachments++;
                c->deferred[slot / 64] |= mask;
                return OK;
            }
        }
        g->backend.context_resource(g->backend.opaque, ctx, a, op == 0x202);
        if (op == 0x202 && !r->owner)
            r->owner = ctx;
        return OK;
    }
    case 0x204: {
        NEED(72);
        uint32_t desc[11];
        memcpy(desc, p + 24, sizeof desc);
        uint64_t bytes = desc[4];
        if (!a || resource(g, a) || !bytes || desc[1] > 18 || desc[4] > MAX_GPU_BYTES)
            return BAD_PARAMETER;
        if (desc[1]) {
            if (!desc[5] || !desc[6] || !desc[7] || desc[4] > 16384 || desc[5] > 16384 ||
                desc[6] > 2048 || desc[7] > 2048 || desc[8] > 15 || desc[9] > 16)
                return BAD_PARAMETER;
            const uint32_t factors[] = {desc[5], desc[6], desc[7], 4};
            for (unsigned i = 0; i < 4; i++) {
                if (bytes > MAX_GPU_BYTES / factors[i])
                    return OOM;
                bytes *= factors[i];
            }
        }
        r = new_resource(g, a, bytes);
        if (!r)
            return OOM;
        if (g->backend.resource_create(g->backend.opaque, desc)) {
            unref(g, r);
            return BAD;
        }
        r->blob = 2;
        r->format = desc[2];
        r->width = desc[4];
        r->height = desc[5];
        r->owner = ctx;
        return OK;
    }
    case 0x205:
    case 0x206: {
        NEED(72);
        RES(u32(p + 56));
        if (!r->blob)
            return BAD_RESOURCE;
        /* The driver also emits context-zero transfers of legacy typed
           resources. virglrenderer handles these on its global context. */
        uint32_t ctx_status = !ctx && r->blob == 2 ? OK : assure_context(g, ctx, r->blob == 2);
        if (ctx_status != OK) return ctx_status;
        WinGpuBox box;
        memcpy(&box, p + 24, sizeof box);
        if (g->backend.transfer(g->backend.opaque, r->id, ctx, op == 0x206, u32(p + 60), u32(p + 64),
                                u32(p + 68), &box, u64(p + 48)))
            return BAD;
        if (op == 0x206) {
            for (uint32_t i = 0; i < r->niov; i++) {
                /* Renderer writes can change guest code; notify all attached RAM pages. */
                for (int j = 0; j < g->vio.m->nram; j++) {
                    HvRam *ram = &g->vio.m->ram[j];
                    uintptr_t at = (uintptr_t)r->iov[i].iov_base, base = (uintptr_t)ram->host;
                    if (at >= base && at - base < ram->size)
                        hv_dma_written(g->vio.m, ram->pa + (at - base), r->iov[i].iov_len);
                }
            }
        } else if (r->id == g->scanout) {
            r->owner = ctx;
            *scanout_changed = 1;
        }
        return OK;
    }
    case 0x207: {
        NEED(32);
        if (!a || a % 4 || a > n - 32)
            return BAD_PARAMETER;
        uint32_t destination = 0;
        GpuContext *c = context_record(g, ctx, 0);
        int desktop = (!c || !c->capset || c->capset == 1 || c->capset == 2) &&
                      desktop_stream(g, p + 32, a, &destination);
        uint32_t ctx_status = assure_context(g, ctx, desktop);
        if (ctx_status != OK) return ctx_status;
        if (g->backend.submit(g->backend.opaque, ctx, (void *)(p + 32), a)) return BAD;
        g->submissions++;
        g->submitted_bytes += a;
        if (desktop && destination) {
            Resource *primary = resource(g, destination);
            if (primary) {
                primary->owner = ctx;
                *scanout_changed = 1;
            }
        }
        return OK;
    }
    case 0x208: {
        NEED(40);
        RES(a);
        uint64_t offset = u64(p + 32), bytes = 0;
        void *map = NULL;
        uint32_t info = 0;
        if (r->blob != 1 || !(r->flags & 1) || r->map || offset % 65536 ||
            offset > HV_GPU_HOSTMEM_SIZE || r->size > HV_GPU_HOSTMEM_SIZE - offset)
            return BAD_PARAMETER;
        unsigned pos = mapping_after(g, offset);
        Resource *previous = pos ? g->mappings[pos - 1] : NULL;
        if ((previous && offset - previous->map_offset < previous->map_size) ||
            (pos < g->mapping_count && g->mappings[pos]->map_offset - offset < r->size))
            return BAD_PARAMETER;
        if (g->backend.map(g->backend.opaque, a, &map, &bytes, &info) || !map || bytes < r->size)
            return BAD;
        r->map = map;
        r->map_size = r->size;
        r->map_offset = offset;
        memmove(&g->mappings[pos + 1], &g->mappings[pos],
                (g->mapping_count - pos) * sizeof *g->mappings);
        g->mappings[pos] = r;
        g->mapping_count++;
        *scanout_changed = r->id == g->scanout && !g->texture;
        w32(out + 24, info);
        w32(out + 28, 0);
        *out_size = 32;
        return 0x1106;
    }
    case 0x209:
        NEED(32);
        RES(a);
        if (!r->blob)
            return BAD_RESOURCE;
        unmap(g, r);
        return OK;
    default:
        return BAD;
    }
#undef NEED
#undef RES
}
static uint8_t *command_buffer(HvVirtioGpu *g, size_t bytes) {
    if (bytes > COMMAND_CACHE_LIMIT) return malloc(bytes);
    if (bytes > g->command_buffer_size) {
        size_t size = g->command_buffer_size ? g->command_buffer_size : 1024;
        while (size < bytes) size *= 2;
        uint8_t *buffer = realloc(g->command_buffer, size);
        if (!buffer) return NULL;
        g->command_buffer = buffer;
        g->command_buffer_size = size;
    }
    return g->command_buffer;
}

static unsigned drain_queue(HvVirtio *v, int qi, unsigned budget) {
    HvVirtioGpu *g = v->dev;
    HvVirtqElem e;
    int popped;
    unsigned batch = 0;
    for (; batch < budget && (popped = hv_virtq_pop(v, qi, &e)) != 0; batch++) {
        if (qi == 1) {
            uint8_t p[56];
            if (popped > 0 && hv_virtq_read(v, &e, 0, p, sizeof p) == sizeof p &&
                (u32(p) == 0x300 || u32(p) == 0x301) && u32(p + 24) == 0) {
                uint32_t x = u32(p + 28), y = u32(p + 32);
                if (x != g->cursor_x || y != g->cursor_y || u32(p) == 0x300)
                    g->cursor_revision++;
                g->cursor_x = x;
                g->cursor_y = y;
                if (u32(p) == 0x300) {
                    g->cursor_image_revision++;
                    Resource *r = resource(g, u32(p + 40));
                    g->cursor_id = r && !r->blob && r->width == 64 && r->height == 64 ? r->id : 0;
                    g->hot_x = u32(p + 44);
                    g->hot_y = u32(p + 48);
                    if (g->hot_x >= 64 || g->hot_y >= 64)
                        g->cursor_id = 0;
                }
            }
            hv_virtq_push(v, 1, &e, 0);
            g->interrupt_pending |= 2u;
            continue;
        }
        uint64_t readable = 0;
        for (int i = 0; i < e.nseg; i++)
            if (!e.seg[i].write)
                readable += e.seg[i].len;
        uint8_t out[4120], header[24] = {0};
        memset(out, 0, sizeof header);
        uint32_t size = 24, status = BAD_PARAMETER;
        int scanout_changed = 0;
        WinFrameRect damage = {0};
        uint64_t writable = hv_virtq_writable(&e);
        if (popped > 0 && readable >= 24 && readable <= MAX_COMMAND && writable >= 24 &&
            hv_virtq_read(v, &e, 0, header, 24) == 24) {
            g->control_requests++;
            g->last_command = u32(header);
            memcpy(out, header, 24);
            w32(out + 4, u32(header + 4) & 3u);
            uint8_t local[512];
            uint8_t *p = readable <= sizeof local ? local : command_buffer(g, (size_t)readable);
            if (!p)
                status = OOM;
            else {
                memcpy(p, header, sizeof header);
                uint32_t body = (uint32_t)readable - sizeof header;
                if (!(u32(header + 4) & ~3u) &&
                    hv_virtq_read(v, &e, sizeof header, p + sizeof header, body) == body)
                    status = command(g, p, (size_t)readable, out, &size, &scanout_changed, &damage);
                if (readable > COMMAND_CACHE_LIMIT) free(p);
            }
        }
        if (writable < size) {
            status = BAD_PARAMETER;
            size = 24;
        }
        if (status >= BAD) {
            record_error(g, u32(header), u32(header + 16), status);
        }
        w32(out, status);
        uint32_t flags = u32(header + 4);
        uint32_t ctx = u32(header + 16);
        uint32_t owner = 0;
        int publish_fence = 0;
        if (status == OK && scanout_changed) {
            Resource *r = resource(g, g->scanout);
            if (r && r->blob && context(g, r->owner)) {
                owner = r->owner;
                publish_fence = 1;
            } else if (r && r->blob == 2) publish_fence = 1;
            else update_scanout(g, damage);
        }
        if (!ctx) ctx = owner;
        if (status == OK && (!ctx || context(g, ctx)) && (flags & 1)) {
            uint32_t ring = (flags & 2) ? header[20] : 0;
            int publish = publish_fence && ctx == owner;
            if (ring >= 64 || (!ctx && ring) || defer_fence(g, &e, out, ctx, ring, publish)) {
                w32(out, OOM);
                complete(g, &e, out, 24);
                if (publish_fence) g->scanout_dirty = 1;
            } else if (publish_fence) {
                if (!publish) g->scanout_dirty = 1;
                else if (!ring) g->scanout_dirty = 0;
            }
        } else {
            /* The host still needs to wait before sampling a new scanout. An
             * unfenced guest command must not wait for that internal fence.
             * Merge refreshes into one presentation fence after this batch. */
            complete(g, &e, out, size);
            if (publish_fence) g->scanout_dirty = 1;
        }
    }
    return batch;
}
static Resource *mapped_at(HvVirtioGpu *g, uint64_t off, unsigned size) {
    if (!size || size > 8 || off > HV_GPU_HOSTMEM_SIZE - size)
        return NULL;
    Resource *r = g->last_map;
    if (r && r->map && r->map_size >= size && off >= r->map_offset &&
        off - r->map_offset <= r->map_size - size)
        return r;
    unsigned pos = mapping_after(g, off);
    if (!pos) return NULL;
    r = g->mappings[pos - 1];
    if (r->map_size < size || off - r->map_offset > r->map_size - size) return NULL;
    g->last_map = r;
    return r;
}
static uint64_t bar_read(HvPciDev *d, int bar, uint64_t off, unsigned size) {
    HvVirtioGpu *g = ((HvVirtio *)d->opaque)->dev;
    if (bar != 0)
        return g->transport_read(d, bar, off, size);
    Resource *r = mapped_at(g, off, size);
    uint64_t value = 0;
    if (r)
        memcpy(&value, (uint8_t *)r->map + (size_t)(off - r->map_offset), size);
    return value;
}
static void bar_write(HvPciDev *d, int bar, uint64_t off, uint64_t value, unsigned size) {
    HvVirtioGpu *g = ((HvVirtio *)d->opaque)->dev;
    if (bar != 0) {
        g->transport_write(d, bar, off, value, size);
        return;
    }
    Resource *r = mapped_at(g, off, size);
    if (r)
        memcpy((uint8_t *)r->map + (size_t)(off - r->map_offset), &value, size);
}
static void perform_reset(HvVirtio *v) {
    HvVirtioGpu *g = v->dev;
    g->interrupt_pending = 0;
    clear_scanout(g);
    g->cursor_id = 0;
    g->cursor_revision++;
    g->cursor_image_revision++;
    pthread_mutex_lock(&g->fence_mu);
    Pending *p = g->pending;
    g->pending = g->pending_tail = NULL;
    g->pending_count = 0;
    g->completed_count = 0;
    memset(g->fence_buckets, 0, sizeof g->fence_buckets);
    pthread_mutex_unlock(&g->fence_mu);
    while (p) {
        Pending *next = p->next;
        free(p);
        p = next;
    }
    for (unsigned i = 0; i < MAX_RES; i++)
        if (g->resources[i].id)
            unref(g, &g->resources[i]);
    g->backend.reset(g->backend.opaque);
    memset(g->contexts, 0, sizeof g->contexts);
}
static void notify(HvVirtio *v, int qi) {
    (void)qi;
    HvVirtioGpu *g = v->dev;
    if (g->wake) g->wake(g->wake_opaque);
    else if (hv_self != v->m->cpu)
        hv_machine_wake(v->m);
}
static void reset(HvVirtio *v) {
    HvVirtioGpu *g = v->dev;
    g->reset_pending = 1;
    if (g->wake) g->wake(g->wake_opaque);
}
static void config_write(HvVirtio *v, uint32_t off, uint64_t value, unsigned size) {
    if (off == 4 && size == 4)
        w32(v->config, u32(v->config) & ~(uint32_t)value);
}
HvVirtioGpu *hv_virtio_gpu_create(HvMachine *m, HvPcie *p, WinGpuBackend *backend) {
    if (!backend || !backend->opaque || !backend->cap_size || backend->cap_size > 4096)
        return NULL;
    HvVirtioGpu *g = calloc(1, sizeof *g);
    if (!g)
        return NULL;
    for (unsigned i = MAX_RES; i > 0; i--) {
        g->resources[i - 1].next = g->free_resources;
        g->free_resources = &g->resources[i - 1];
    }
    pthread_mutex_init(&g->fence_mu, NULL);
    g->backend = *backend;
    if (!g->backend.num_capsets) {
        g->backend.num_capsets = 1;
        g->backend.capsets[0] =
            (WinGpuCapset){backend->capset, backend->cap_version, backend->cap_size};
    }
    if (g->backend.num_capsets > 3) {
        pthread_mutex_destroy(&g->fence_mu);
        free(g);
        return NULL;
    }
    for (unsigned i = 0; i < g->backend.num_capsets; i++)
        if (!g->backend.capsets[i].size || g->backend.capsets[i].size > 4096) {
            pthread_mutex_destroy(&g->fence_mu);
            free(g);
            return NULL;
        }
    /* VIRGL means a 3D command queue; the advertised capset selects Neptune,
     * rather than claiming an OpenGL/VirGL or Direct3D 12 implementation. */
    hv_virtio_init(&g->vio, m, 16, 0x038000, 2, 1u | 2u | 8u | 16u);
    g->vio.dev = g;
    g->vio.notify = notify;
    g->vio.reset = reset;
    g->vio.config_write = config_write;
    g->vio.config_len = 16;
    w32(g->vio.config, 1);
    w32(g->vio.config + 8, 1);
    w32(g->vio.config + 12, g->backend.num_capsets);
    g->transport_read = g->vio.pci.bar_read;
    g->transport_write = g->vio.pci.bar_write;
    g->vio.pci.bar_read = bar_read;
    g->vio.pci.bar_write = bar_write;
    hv_pci_add_bar_flags(&g->vio.pci, 0, HV_GPU_HOSTMEM_SIZE, 1, 1);
    /* VirtIO PCI shared-memory capability: host-visible region ID 1, BAR 0. */
    g->vio.pci.config[0x71] = 0x84;
    uint8_t *c = g->vio.pci.config + 0x84;
    c[0] = 9;
    c[2] = 24;
    c[3] = 8;
    c[4] = 0;
    c[5] = 1;
    w32(c + 12, (uint32_t)HV_GPU_HOSTMEM_SIZE);
    w32(c + 20, (uint32_t)(HV_GPU_HOSTMEM_SIZE >> 32));
    /* The signed WDDM driver assigns configuration vector zero before it
       creates queues, even with INTx selected. Advertise and implement the
       MSI-X table; only deliver MSI-X if PCI enables it. */
    hv_pci_add_bar(&g->vio.pci, 2, 0x1000, 0);
    hv_pci_add_msix(&g->vio.pci, 0xa0, 2, 0, 0x800, 3);
    if (hv_pcie_attach(p, &g->vio.pci) < 0) {
        pthread_mutex_destroy(&g->fence_mu);
        free(g);
        return NULL;
    }
    g->backend.set_fence_callback(g->backend.opaque, fence_done, g);
    memset(backend, 0, sizeof *backend);
    return g;
}
int hv_virtio_gpu_has_work(HvVirtioGpu *g) {
    if (!g)
        return 0;
    if (g->reset_pending || g->pending_count || g->scanout_dirty)
        return 1;
    /* Checking the ring index also notices entries published without a new
     * doorbell, including a batch that filled the previous poll's budget. */
    return (g->vio.status & 4) &&
           (hv_virtq_has_available(&g->vio, 0) || hv_virtq_has_available(&g->vio, 1));
}

void hv_virtio_gpu_set_wakeup(HvVirtioGpu *g, void (*wake)(void *), void *opaque) {
    g->wake_opaque = opaque;
    g->wake = wake;
}

int hv_virtio_gpu_poll_batch(HvVirtioGpu *g, unsigned budget) {
    if (!g)
        return 0;
    /* All GL calls stay on the designated renderer owner. The guest
       doorbell only signals work, so EGL contexts never migrate. */
    g->backend.poll(g->backend.opaque);
    if (g->reset_pending) {
        perform_reset(&g->vio);
        g->reset_pending = 0;
    }
    uint64_t previous_revision = g->scanout_revision;
    retire(g);
    int more = 0;
    if (g->vio.status & 4)
        for (int qi = 1; qi >= 0; qi--)
            if (g->vio.q[qi].enabled) {
                unsigned processed = drain_queue(&g->vio, qi, budget);
                if (processed == budget && hv_virtq_has_available(&g->vio, qi)) more = 1;
            }
    retire(g);
    /* A single readback covers all completed updates to the current scanout. */
    readback_scanout(g);
    if (g->scanout_revision == previous_revision || !g->frame_ready) {
        schedule_scanout_fence(g);
        retire(g);
        readback_scanout(g);
    }
    if (g->interrupt_pending) {
        for (unsigned q = 0; q < g->vio.nq; q++)
            if (g->interrupt_pending & (1u << q)) hv_virtio_interrupt_queue(&g->vio, q);
        g->interrupt_pending = 0;
    }
    return more;
}
void hv_virtio_gpu_poll(HvVirtioGpu *g) {
    hv_virtio_gpu_poll_batch(g, QUEUE_BATCH);
}
void hv_virtio_gpu_destroy(HvVirtioGpu *g) {
    if (!g)
        return;
    hv_virtio_reset(&g->vio);
    if (g->vio.pci.bus)
        g->vio.pci.bus->dev[g->vio.pci.slot] = NULL;
    perform_reset(&g->vio);
    g->backend.destroy(g->backend.opaque);
    free(g->command_buffer);
    pthread_mutex_destroy(&g->fence_mu);
    free(g);
}
void hv_virtio_gpu_reset(HvVirtioGpu *g) {
    if (g)
        hv_virtio_reset(&g->vio);
}
int hv_virtio_gpu_frame_info(HvVirtioGpu *g, WinRamfb *f) {
    Resource *r = g ? resource(g, g->scanout) : NULL;
    if (!r || !f || (!g->texture && !r->pixels && !r->map))
        return 0;
    if (!g->frame_ready || g->reset_pending)
        return -1;
    *f = (WinRamfb){.addr = (uint64_t)g->generation << 32 | r->id,
                    .width = g->width,
                    .height = g->height,
                    .stride = g->stride,
                    .fourcc = fourcc(r->format)};
    return 1;
}

void hv_virtio_gpu_revisions(const HvVirtioGpu *g, uint64_t *scanout, uint64_t *cursor) {
    *scanout = g->scanout_revision;
    *cursor = g->cursor_revision;
}

void hv_virtio_gpu_get_stats(const HvVirtioGpu *g, HvVirtioGpuStats *stats) {
    unsigned contexts = 0;
    for (unsigned i = 0; i < MAX_CTX; i++) contexts += g->contexts[i].active != 0;
    *stats = (HvVirtioGpuStats){
        .control_requests = g->control_requests,
        .control_errors = g->control_errors,
        .submissions = g->submissions,
        .submitted_bytes = g->submitted_bytes,
        .readbacks = g->readbacks,
        .context_failures = g->context_failures,
        .context_recoveries = g->context_recoveries,
        .deferred_attachments = g->deferred_attachments,
        .device_status = g->vio.status,
        .last_command = g->last_command,
        .last_failed_command = g->last_failed_command,
        .last_error = g->last_error,
        .first_failed_command = g->first_failed_command,
        .first_error = g->first_error,
        .first_error_context = g->first_error_context,
        .last_error_context = g->last_error_context,
        .last_backend_error = g->last_backend_error,
        .pending_fences = g->pending_count,
        .active_contexts = contexts,
        .scanout = g->scanout,
        .scanout_ready = g->frame_ready && !g->reset_pending,
        .native_texture = g->texture != NULL,
        .dedicated_worker = g->wake != NULL,
        .scanout_revision = g->scanout_revision,
    };
}
static int same_frame(HvVirtioGpu *g, const WinRamfb *expected) {
    WinRamfb f;
    if (!expected || hv_virtio_gpu_frame_info(g, &f) != 1)
        return 0;
    return f.addr == expected->addr && f.width == expected->width && f.height == expected->height &&
           f.stride == expected->stride && f.fourcc == expected->fourcc;
}
int hv_virtio_gpu_frame_blit(HvVirtioGpu *g, const WinRamfb *expected, void *dst, size_t cap,
                             size_t row) {
    return hv_virtio_gpu_frame_update(g, expected, 0, 0, dst, cap, row);
}

static WinFrameRect scanout_damage_since(const HvVirtioGpu *g, uint64_t previous_revision) {
    uint64_t count = g->scanout_revision - previous_revision;
    if (!previous_revision || count > SCANOUT_HISTORY) return full_scanout(g);
    WinFrameRect damage = g->scanout_damage[g->scanout_revision % SCANOUT_HISTORY];
    for (uint64_t age = 1; age < count; age++) {
        WinFrameRect r = g->scanout_damage[(g->scanout_revision - age) % SCANOUT_HISTORY];
        uint32_t x = damage.x < r.x ? damage.x : r.x;
        uint32_t y = damage.y < r.y ? damage.y : r.y;
        uint32_t right = damage.x + damage.width > r.x + r.width ? damage.x + damage.width : r.x + r.width;
        uint32_t bottom = damage.y + damage.height > r.y + r.height ? damage.y + damage.height : r.y + r.height;
        damage = (WinFrameRect){x, y, right - x, bottom - y};
    }
    return damage;
}

int hv_virtio_gpu_frame_update(HvVirtioGpu *g, const WinRamfb *expected, uint64_t previous_frame,
                               uint64_t previous_revision, void *dst, size_t cap, size_t row) {
    if (!same_frame(g, expected))
        return 0;
    Resource *r = resource(g, g->scanout);
    if (r->blob == 2 && g->texture) return 0;
    void *src = r->pixels ? r->pixels : r->map;
    if (!src)
        return 0;
    WinRamfb f = *expected;
    f.addr = g->offset + (uint64_t)g->y * g->stride + g->x * 4;
    if (previous_frame == expected->addr && previous_revision == g->scanout_revision) return 1;
    WinFrameRect damage = previous_frame == expected->addr ?
                          scanout_damage_since(g, previous_revision) : full_scanout(g);
    return win_frame_blit_rect(&f, damage, src, 0, r->size, dst, cap, row);
}
void *hv_virtio_gpu_metal_texture(HvVirtioGpu *g, const WinRamfb *expected, WinFrameRect *visible) {
    if (!same_frame(g, expected) || !g->texture) return NULL;
    g->scanout_present_until = 0;
    if (visible) *visible = (WinFrameRect){g->x, g->y, g->width, g->height};
    return g->texture;
}
uint64_t hv_virtio_gpu_cursor_image_revision(const HvVirtioGpu *g) {
    return g->cursor_image_revision;
}

int hv_virtio_gpu_cursor(HvVirtioGpu *g, void *dst, size_t cap, int32_t position[4]) {
    Resource *r = g ? resource(g, g->cursor_id) : NULL;
    if (!r || !r->pixels || (dst && cap < 64 * 64 * 4) || !position)
        return 0;
    position[0] = (int32_t)g->cursor_x;
    position[1] = (int32_t)g->cursor_y;
    position[2] = (int32_t)g->hot_x;
    position[3] = (int32_t)g->hot_y;
    if (!dst) return 1;
    memcpy(dst, r->pixels, 64 * 64 * 4);
    if (r->format == 67 || r->format == 68)
        for (size_t i = 0; i < 64 * 64 * 4; i += 4) {
            uint8_t *p = (uint8_t *)dst + i, t = p[0];
            p[0] = p[2];
            p[2] = t;
        }
    return 1;
}
