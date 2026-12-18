/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_backend.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if (defined(__APPLE__) && !defined(HENGE_WINDOWS_HOST_TEST)) || defined(HENGE_GPU_BACKEND_TEST)
#include <dlfcn.h>
#define VIRGL_RENDERER_UNSTABLE_APIS
#include "../third_party/neptune/virglrenderer.h"

extern void *hv_metal_texture_from_fd(int fd, uint32_t w, uint32_t h, uint32_t format, uint32_t stride,
                                      uint32_t offset);
extern void hv_metal_texture_release(void *texture);
typedef struct {
    void *library;
    WinGpuFenceDone done;
    void *cookie;
    struct virgl_renderer_callbacks callbacks;
    void *egl_display, *egl_config, *egl_root;
    pthread_t gl_thread;
    int gl_thread_set;
    void *(*eglGetProcAddress)(const char *);
    uint32_t (*eglInitialize)(void *, int32_t *, int32_t *);
    uint32_t (*eglBindAPI)(uint32_t);
    uint32_t (*eglChooseConfig)(void *, const int32_t *, void **, int32_t, int32_t *);
    void *(*eglCreateContext)(void *, void *, void *, const int32_t *);
    uint32_t (*eglDestroyContext)(void *, void *);
    uint32_t (*eglMakeCurrent)(void *, void *, void *, void *);
    uint32_t (*eglTerminate)(void *);
#define PROC(name) __typeof__(&name) name
    PROC(virgl_renderer_init);
    PROC(virgl_renderer_cleanup);
    PROC(virgl_renderer_reset);
    PROC(virgl_renderer_get_cap_set);
    PROC(virgl_renderer_fill_caps);
    PROC(virgl_renderer_context_create_with_flags);
    PROC(virgl_renderer_context_destroy);
    PROC(virgl_renderer_resource_create_blob);
    PROC(virgl_renderer_resource_unref);
    PROC(virgl_renderer_resource_create);
    PROC(virgl_renderer_create_handle_for_scanout);
    PROC(virgl_renderer_release_handle_for_scanout);
    PROC(virgl_renderer_force_ctx_0);
    PROC(virgl_renderer_resource_attach_iov);
    PROC(virgl_renderer_resource_detach_iov);
    PROC(virgl_renderer_ctx_attach_resource);
    PROC(virgl_renderer_ctx_detach_resource);
    PROC(virgl_renderer_submit_cmd);
    PROC(virgl_renderer_create_fence);
    PROC(virgl_renderer_context_create_fence);
    PROC(virgl_renderer_resource_map);
    PROC(virgl_renderer_resource_unmap);
    PROC(virgl_renderer_resource_get_map_info);
    PROC(virgl_renderer_resource_export_blob);
    PROC(virgl_renderer_transfer_read_iov);
    PROC(virgl_renderer_transfer_write_iov);
    PROC(virgl_renderer_poll);
#undef PROC
} Renderer;
/* Keep Objective-C frameworks loaded for the process lifetime. Metal retains
 * objects/blocks after a guest session and Objective-C classes cannot unload. */
static void *renderer_library, *dxmt_library, *egl_library, *gles_library;
static void *gl_create(void *cookie, int scanout, struct virgl_renderer_gl_ctx_param *param) {
    Renderer *r = cookie;
    (void)scanout;
    const int32_t attributes[] = {0x3098, param->major_ver, 0x30fb, param->minor_ver, 0x3038};
    void *ctx = r->eglCreateContext(r->egl_display, r->egl_config, param->shared ? r->egl_root : NULL,
                                    attributes);
    if (ctx && !r->egl_root)
        r->egl_root = ctx;
    return ctx;
}
static void gl_destroy(void *cookie, void *ctx) {
    Renderer *r = cookie;
    r->eglDestroyContext(r->egl_display, ctx);
    if (ctx == r->egl_root)
        r->egl_root = NULL;
}
static int gl_current(void *cookie, int scanout, void *ctx) {
    Renderer *r = cookie;
    (void)scanout;
    return r->eglMakeCurrent(r->egl_display, NULL, NULL, ctx) ? 0 : -1;
}
static void *gl_display(void *cookie) { return ((Renderer *)cookie)->egl_display; }
static void bind_thread(Renderer *r) {
    if (!r->gl_thread_set) {
        if (!r->eglMakeCurrent(r->egl_display, NULL, NULL, r->egl_root))
            return;
        r->virgl_renderer_force_ctx_0();
        r->gl_thread = pthread_self();
        r->gl_thread_set = 1;
    }
}
static void fence_callback(void *cookie, uint32_t ctx, uint32_t ring, uint64_t token) {
    Renderer *r = cookie;
    if (r->done)
        r->done(r->cookie, ctx, ring, token);
}
static void legacy_fence(void *cookie, uint32_t token) {
    fence_callback(cookie, 0, 0, WIN_GPU_LEGACY_TOKEN | token);
}
static void caps(void *p, uint32_t id, uint32_t version, void *out) {
    ((Renderer *)p)->virgl_renderer_fill_caps(id, version, out);
}
static void set_fence_callback(void *p, WinGpuFenceDone done, void *cookie) {
    Renderer *r = p;
    r->done = done;
    r->cookie = cookie;
}
static int ctx_create(void *p, uint32_t id, uint32_t flags, const char *name, uint32_t n) {
    Renderer *r = p;
    /* VirGL creates a sub-context and changes EGL's current context. Return
       to ctx0 so virglrenderer and EGL agree before the next control command. */
    r->virgl_renderer_force_ctx_0();
    int result = r->virgl_renderer_context_create_with_flags(id, flags, n, name);
    r->virgl_renderer_force_ctx_0();
    if (result) fprintf(stderr, "winvm: renderer context %u capset %u failed (%d)\n", id, flags, result);
    return result;
}
static void ctx_destroy(void *p, uint32_t id) { ((Renderer *)p)->virgl_renderer_context_destroy(id); }
static int blob_create(void *p, uint32_t id, uint32_t ctx, uint32_t mem, uint32_t flags, uint64_t blob,
                       uint64_t bytes, const struct iovec *iov, uint32_t count) {
    struct virgl_renderer_resource_create_blob_args a = {.res_handle = id,
                                                         .ctx_id = ctx,
                                                         .blob_mem = mem,
                                                         .blob_flags = flags,
                                                         .blob_id = blob,
                                                         .size = bytes,
                                                         .iovecs = iov,
                                                         .num_iovs = count};
    return ((Renderer *)p)->virgl_renderer_resource_create_blob(&a);
}
static int resource_create(void *p, const uint32_t *description) {
    Renderer *r = p;
    struct virgl_renderer_resource_create_args a;
    _Static_assert(sizeof a == 44, "virgl resource-create ABI");
    memcpy(&a, description, sizeof a);
    r->virgl_renderer_force_ctx_0();
    return r->virgl_renderer_resource_create(&a, NULL, 0);
}
static void resource_unref(void *p, uint32_t id) { ((Renderer *)p)->virgl_renderer_resource_unref(id); }
static int attach(void *p, uint32_t id, struct iovec *iov, uint32_t count) {
    return ((Renderer *)p)->virgl_renderer_resource_attach_iov((int)id, iov, (int)count);
}
static void detach(void *p, uint32_t id) {
    ((Renderer *)p)->virgl_renderer_resource_detach_iov((int)id, NULL, NULL);
}
static void ctx_resource(void *p, uint32_t ctx, uint32_t id, int attach_resource) {
    Renderer *r = p;
    if (attach_resource)
        r->virgl_renderer_ctx_attach_resource((int)ctx, (int)id);
    else
        r->virgl_renderer_ctx_detach_resource((int)ctx, (int)id);
}
static int submit(void *p, uint32_t ctx, void *commands, uint32_t bytes) {
    return ((Renderer *)p)->virgl_renderer_submit_cmd(commands, (int)ctx, (int)(bytes / 4));
}
static int fence(void *p, uint32_t ctx, uint32_t ring, uint64_t token) {
    Renderer *r = p;
    if (!ctx) return r->virgl_renderer_create_fence((int)(uint32_t)token, 0);
    return r->virgl_renderer_context_create_fence(ctx, 0, ring, token);
}
static int map(void *p, uint32_t id, void **ptr, uint64_t *size, uint32_t *info) {
    Renderer *r = p;
    if (r->virgl_renderer_resource_map(id, ptr, size))
        return -1;
    if (r->virgl_renderer_resource_get_map_info(id, info)) {
        r->virgl_renderer_resource_unmap(id);
        return -1;
    }
    return 0;
}
static void unmap(void *p, uint32_t id) { ((Renderer *)p)->virgl_renderer_resource_unmap(id); }
static int transfer(void *p, uint32_t id, uint32_t ctx, int read, uint32_t level, uint32_t stride,
                    uint32_t layer, WinGpuBox *box, uint64_t offset) {
    Renderer *r = p;
    if (read)
        return r->virgl_renderer_transfer_read_iov(id, ctx, level, stride, layer,
                                                   (struct virgl_box *)box, offset, NULL, 0);
    return r->virgl_renderer_transfer_write_iov(id, ctx, (int)level, stride, layer,
                                                (struct virgl_box *)box, offset, NULL, 0);
}
static void *texture(void *p, uint32_t id, uint32_t w, uint32_t h, uint32_t format, uint32_t stride,
                     uint32_t offset) {
    Renderer *r = p;
    r->virgl_renderer_force_ctx_0();
    virgl_renderer_native_handle handle = NULL;
    enum virgl_renderer_native_handle_type native_type =
        r->virgl_renderer_create_handle_for_scanout(id, w, h, format, 0, stride, offset, &handle);
    if (native_type == VIRGL_NATIVE_HANDLE_METAL_TEXTURE)
        return handle;
    if (native_type != VIRGL_NATIVE_HANDLE_NONE)
        r->virgl_renderer_release_handle_for_scanout(native_type, handle);
    uint32_t type = 0;
    int fd = -1;
    if (r->virgl_renderer_resource_export_blob(id, &type, &fd))
        return NULL;
    /* The Metal buffer owns an independent mmap, so it survives resource
     * deletion, TDR/reset and guest shutdown until the GPU finishes reading. */
    if (type != VIRGL_RENDERER_BLOB_FD_TYPE_SHM) {
        if (fd >= 0)
            close(fd);
        return NULL;
    }
    return hv_metal_texture_from_fd(fd, w, h, format, stride, offset);
}
static void release_texture(void *p, void *t) {
    (void)p;
    hv_metal_texture_release(t);
}
static int readback(void *p, uint32_t id, uint32_t w, uint32_t h, uint32_t stride, void *dst) {
    Renderer *r = p;
    WinGpuBox box = {0, 0, 0, w, h, 1};
    struct iovec iov = {dst, (size_t)stride * h};
    return r->virgl_renderer_transfer_read_iov(id, 0, 0, stride, 0, (struct virgl_box *)&box, 0, &iov,
                                               1);
}
static void poll(void *p) {
    Renderer *r = p;
    bind_thread(r);
    r->virgl_renderer_poll();
}
static void reset(void *p) {
    Renderer *r = p;
    bind_thread(r);
    r->virgl_renderer_reset();
}
static void destroy(void *p) {
    Renderer *r = p;
    bind_thread(r);
    r->virgl_renderer_cleanup(r);
    r->eglMakeCurrent(r->egl_display, NULL, NULL, NULL);
    r->eglTerminate(r->egl_display);
    free(r);
}
static void release_com(void *obj) {
    if (obj) {
        uint32_t (*release)(void *) = NULL;
        void **vt = *(void ***)obj;
        memcpy(&release, vt + 2, sizeof release);
        release(obj);
    }
}
int win_gpu_backend_open(WinGpuBackend *b, const char *frameworks, char *error, size_t cap) {
    const char *why = "DirectX framework initialization failed.";
    int initialized = 0;
    memset(b, 0, sizeof *b);
    Renderer *r = calloc(1, sizeof *r);
    if (!r)
        return -1;
    char renderer_path[4096], dxmt_path[4096], egl_path[4096], gles_path[4096];
    if (!frameworks || !*frameworks ||
        snprintf(renderer_path, sizeof renderer_path, "%s/virglrenderer.1.framework/virglrenderer.1",
                 frameworks) >= (int)sizeof renderer_path ||
        snprintf(dxmt_path, sizeof dxmt_path, "%s/dxmt-native.framework/dxmt-native", frameworks) >=
            (int)sizeof dxmt_path) {
        why = "Invalid DirectX framework directory.";
        goto fail;
    }
    if (!dxmt_library)
        dxmt_library = dlopen(dxmt_path, RTLD_NOW | RTLD_LOCAL);
    if (!dxmt_library) {
        why = dlerror();
        goto fail;
    }
    setenv("NPT_BACKEND", "dxmt", 1);
    setenv("NPT_D3D11_LIBRARY_PATH", dxmt_path, 1);
    setenv("NPT_DXGI_LIBRARY_PATH", dxmt_path, 1);
    setenv("NPT_D3D12_LIBRARY_PATH", dxmt_path, 1);
    /* Verify a hardware D3D11 device. Loading a library alone is not proof
     * that this iPad's GPU can initialize the translation backend. */
    typedef int32_t (*CreateDevice)(void *, uint32_t, void *, uint32_t, const uint32_t *, uint32_t,
                                    uint32_t, void **, uint32_t *, void **);
    CreateDevice create = NULL;
    void *symbol = dlsym(dxmt_library, "D3D11CreateDevice");
    memcpy(&create, &symbol, sizeof create);
    if (!create) {
        why = "DXMT has no D3D11CreateDevice entry point.";
        goto fail;
    }
    const uint32_t levels[] = {0xb100, 0xb000, 0xa100, 0xa000};
    uint32_t level = 0;
    void *device = NULL, *ctx = NULL;
    int32_t hr = create(NULL, 1, NULL, 0, levels, 4, 7, &device, &level, &ctx);
    release_com(ctx);
    release_com(device);
    if (hr < 0 || level < 0xa000) {
        why = "The Metal-backed DirectX 11 hardware device could not be created.";
        goto fail;
    }
    snprintf(egl_path, sizeof egl_path, "%s/EGL.framework/EGL", frameworks);
    snprintf(gles_path, sizeof gles_path, "%s/GLESv2.framework/GLESv2", frameworks);
    if (!gles_library)
        gles_library = dlopen(gles_path, RTLD_NOW | RTLD_GLOBAL);
    if (!egl_library)
        egl_library = dlopen(egl_path, RTLD_NOW | RTLD_GLOBAL);
    if (!gles_library || !egl_library) {
        why = "The ANGLE Metal runtime is missing.";
        goto fail;
    }
#define EGL_LOAD(name)                                                                                 \
    do {                                                                                               \
        void *s = dlsym(egl_library, #name);                                                           \
        if (!s) {                                                                                      \
            why = "Missing ANGLE API: " #name;                                                         \
            goto fail;                                                                                 \
        }                                                                                              \
        memcpy(&r->name, &s, sizeof s);                                                                \
    } while (0)
    EGL_LOAD(eglGetProcAddress);
    EGL_LOAD(eglInitialize);
    EGL_LOAD(eglBindAPI);
    EGL_LOAD(eglChooseConfig);
    EGL_LOAD(eglCreateContext);
    EGL_LOAD(eglDestroyContext);
    EGL_LOAD(eglMakeCurrent);
    EGL_LOAD(eglTerminate);
#undef EGL_LOAD
    void *(*platform_display)(uint32_t, void *, const int32_t *) = NULL;
    symbol = r->eglGetProcAddress("eglGetPlatformDisplayEXT");
    memcpy(&platform_display, &symbol, sizeof symbol);
    if (!platform_display) {
        why = "ANGLE cannot create a Metal EGL display.";
        goto fail;
    }
    const int32_t display_attributes[] = {0x3203, 0x3489, 0x3038}; /* ANGLE, Metal */
    r->egl_display = platform_display(0x3202, NULL, display_attributes);
    int32_t major = 0, minor = 0, count = 0;
    const int32_t config_attributes[] = {0x3033, 1,      0x3040, 0x40,   0x3024, 8,     0x3023,
                                         8,      0x3022, 8,      0x3021, 8,      0x3038};
    if (!r->egl_display || !r->eglInitialize(r->egl_display, &major, &minor) ||
        !r->eglBindAPI(0x30a0) ||
        !r->eglChooseConfig(r->egl_display, config_attributes, &r->egl_config, 1, &count) ||
        count != 1) {
        why = "ANGLE Metal EGL initialization failed.";
        goto fail;
    }
    if (!renderer_library)
        renderer_library = dlopen(renderer_path, RTLD_NOW | RTLD_LOCAL);
    r->library = renderer_library;
    if (!r->library) {
        why = dlerror();
        goto fail;
    }
#define LOAD(name)                                                                                     \
    do {                                                                                               \
        void *s = dlsym(r->library, #name);                                                            \
        if (!s) {                                                                                      \
            why = "Missing renderer API: " #name;                                                      \
            goto fail;                                                                                 \
        }                                                                                              \
        memcpy(&r->name, &s, sizeof s);                                                                \
    } while (0)
    LOAD(virgl_renderer_init);
    LOAD(virgl_renderer_cleanup);
    LOAD(virgl_renderer_reset);
    LOAD(virgl_renderer_get_cap_set);
    LOAD(virgl_renderer_fill_caps);
    LOAD(virgl_renderer_context_create_with_flags);
    LOAD(virgl_renderer_context_destroy);
    LOAD(virgl_renderer_resource_create_blob);
    LOAD(virgl_renderer_resource_unref);
    LOAD(virgl_renderer_resource_create);
    LOAD(virgl_renderer_create_handle_for_scanout);
    LOAD(virgl_renderer_release_handle_for_scanout);
    LOAD(virgl_renderer_force_ctx_0);
    LOAD(virgl_renderer_resource_attach_iov);
    LOAD(virgl_renderer_resource_detach_iov);
    LOAD(virgl_renderer_ctx_attach_resource);
    LOAD(virgl_renderer_ctx_detach_resource);
    LOAD(virgl_renderer_submit_cmd);
    LOAD(virgl_renderer_create_fence);
    LOAD(virgl_renderer_context_create_fence);
    LOAD(virgl_renderer_resource_map);
    LOAD(virgl_renderer_resource_unmap);
    LOAD(virgl_renderer_resource_get_map_info);
    LOAD(virgl_renderer_resource_export_blob);
    LOAD(virgl_renderer_transfer_read_iov);
    LOAD(virgl_renderer_transfer_write_iov);
    LOAD(virgl_renderer_poll);
#undef LOAD
    r->callbacks = (struct virgl_renderer_callbacks){.version = 4,
                                                     .write_fence = legacy_fence,
                                                     .write_context_fence = fence_callback,
                                                     .create_gl_context = gl_create,
                                                     .destroy_gl_context = gl_destroy,
                                                     .make_current = gl_current,
                                                     .get_egl_display = gl_display};
    if (r->virgl_renderer_init(r,
                               VIRGL_RENDERER_USE_GLES | VIRGL_RENDERER_NATIVE_SHARE_TEXTURE |
                                   VIRGL_RENDERER_NEPTUNE | VIRGL_RENDERER_RENDER_SERVER |
                                   VIRGL_RENDERER_USE_EXTERNAL_BLOB,
                               &r->callbacks))
        goto fail;
    initialized = 1;
    uint32_t version = 0, size = 0;
    r->virgl_renderer_get_cap_set(7, &version, &size);
    if (!size || size > 4096) {
        why = "The bundled renderer does not expose the Neptune DirectX capset.";
        goto fail;
    }
    *b = (WinGpuBackend){.opaque = r,
                         .capset = 7,
                         .cap_version = version,
                         .cap_size = size,
                         .caps = caps,
                         .set_fence_callback = set_fence_callback,
                         .context_create = ctx_create,
                         .context_destroy = ctx_destroy,
                         .blob_create = blob_create,
                         .resource_create = resource_create,
                         .resource_unref = resource_unref,
                         .attach = attach,
                         .detach = detach,
                         .context_resource = ctx_resource,
                         .submit = submit,
                         .fence = fence,
                         .map = map,
                         .unmap = unmap,
                         .transfer = transfer,
                         .texture = texture,
                         .release_texture = release_texture,
                         .readback = readback,
                         .poll = poll,
                         .reset = reset,
                         .destroy = destroy};
    const uint32_t ids[] = {7, 1, 2};
    for (unsigned i = 0; i < 3; i++) {
        uint32_t ver = 0, bytes = 0;
        r->virgl_renderer_get_cap_set(ids[i], &ver, &bytes);
        if (bytes && bytes <= 4096)
            b->capsets[b->num_capsets++] = (WinGpuCapset){ids[i], ver, bytes};
    }
    if (b->num_capsets < 2) {
        why = "The Windows driver requires a VirGL shadow context for desktop presentation.";
        goto fail;
    }
    /* A capset reported by the runtime is insufficient: WDDM requires a
       working VirGL context for GDI/shadow blits as well as Neptune for D3D.
       Probe both on the renderer's initialization thread before exposing PCI. */
    uint32_t shadow = 0;
    for (unsigned i = 0; i < b->num_capsets; i++)
        if (b->capsets[i].id == 1 || b->capsets[i].id == 2) shadow = b->capsets[i].id;
    const uint32_t probes[] = {shadow, 7};
    for (unsigned i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        const uint32_t id = UINT32_C(0x7ffffff0) + i;
        if (!probes[i] || ctx_create(r, id, probes[i], "winios-probe", 12) != 0) {
            why = i ? "The Neptune context failed its initialization check." :
                      "The VirGL desktop context failed its initialization check.";
            goto fail;
        }
        ctx_destroy(r, id);
    }
    r->virgl_renderer_force_ctx_0();
    r->eglMakeCurrent(r->egl_display, NULL, NULL, NULL); /* renderer poll binds ctx0 */
    return 0;
fail:
    if (error && cap)
        snprintf(error, cap, "DirectX: %s", why ? why : "Unknown loader error.");
    if (initialized)
        r->virgl_renderer_cleanup(r);
    if (r->egl_display && r->eglTerminate) {
        r->eglMakeCurrent(r->egl_display, NULL, NULL, NULL);
        r->eglTerminate(r->egl_display);
    }
    memset(b, 0, sizeof *b);
    free(r);
    return -1;
}
#else
int win_gpu_backend_open(WinGpuBackend *b, const char *frameworks, char *error, size_t cap) {
    (void)frameworks;
    memset(b, 0, sizeof *b);
    if (error && cap)
        snprintf(error, cap,
                 "DirectX requires the bundled iOS Neptune/DXMT frameworks and Apple Metal.");
    return -1;
}
#endif
