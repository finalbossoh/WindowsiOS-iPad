/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ram_backing.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <unistd.h>
#define HEADROOM (UINT64_C(768) * 1048576)
#define HYBRID_HEADROOM (UINT64_C(1280) * 1048576)
#define HYBRID_QUANTUM (UINT64_C(256) * 1048576)
#define HYBRID_MAX_PHYSICAL (UINT64_C(2) << 30)
#define HYBRID_HIGH_HEADROOM (UINT64_C(2) << 30)
#define HYBRID_HIGH_PHYSICAL (UINT64_C(4) << 30)
#define MAX_RAM ((uint64_t)WIN_RAM_MAX_MIB << 20)
static int failure(char *e, size_t n, const char *why) {
    if (e && n)
        snprintf(e, n, "%s", why);
    return -1;
}
static int sys_failure(char *e, size_t n, const char *why, int code) {
    if (e && n)
        snprintf(e, n, "%s: %s (errno %d).", why, strerror(code), code);
    return -1;
}
/* Keep one contiguous virtual address range for the existing JIT/MMU, but
 * create smaller file mappings inside it. Darwin may reject a single very
 * large mmap even when a contiguous PROT_NONE reservation is possible. */
#define RAM_MAP_CHUNK (256ull << 20)
/* Reserve storage before exposing writable pages to the guest. A sparse file
 * plus a free-space check alone can still SIGBUS when APFS runs out of space. */
static int reserve_file(int fd, off_t bytes) {
#if defined(__APPLE__)
    fstore_t store = {
        .fst_flags = F_ALLOCATEALL, .fst_posmode = F_PEOFPOSMODE, .fst_offset = 0, .fst_length = bytes};
    int result;
    do {
        result = fcntl(fd, F_PREALLOCATE, &store);
    } while (result == -1 && errno == EINTR);
    if (result == -1)
        return -1;
    if (store.fst_bytesalloc < bytes) {
        errno = ENOSPC;
        return -1;
    }
#elif defined(__linux__) || defined(__CYGWIN__)
    int code;
    do {
        code = posix_fallocate(fd, 0, bytes);
    } while (code == EINTR);
    if (code) {
        errno = code;
        return -1;
    }
#else
    errno = ENOTSUP;
    return -1;
#endif
    return ftruncate(fd, bytes);
}
static void *map_file(int fd, size_t size, size_t physical) {
    if (!physical) {
        void *whole = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (whole != MAP_FAILED || size <= RAM_MAP_CHUNK)
            return whole;
    }
    void *base = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED)
        return MAP_FAILED;
    if (physical && mprotect(base, physical, PROT_READ | PROT_WRITE) != 0) {
        int code = errno;
        munmap(base, size);
        errno = code;
        return MAP_FAILED;
    }
    for (size_t off = physical; off < size;) {
        size_t len = size - off;
        if (len > RAM_MAP_CHUNK)
            len = RAM_MAP_CHUNK;
        void *p = mmap((char *)base + off, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd,
                       (off_t)(off - physical));
        if (p == MAP_FAILED) {
            int code = errno;
            munmap(base, size);
            errno = code;
            return MAP_FAILED;
        }
        off += len;
    }
    return base;
}
void win_ram_close(WinRam *r) {
    if (r->data && r->data != MAP_FAILED)
        munmap(r->data, r->size);
    if (r->fd >= 0)
        close(r->fd);
    *r = (WinRam){.fd = -1};
}
static int open_backed(WinRam *r, size_t physical, const char *dir, uint64_t freebytes, char *err, size_t cap) {
    size_t file_bytes = r->size - physical;
    /* Keep a GiB for the app/OS after reserving the entire RAM file. */
    if (freebytes < file_bytes + (1ull << 30)) {
        if (err && cap)
            snprintf(err, cap, "Disk-backed RAM needs %llu MiB of free storage, including the 1 GiB reserve.",
                     (unsigned long long)((file_bytes >> 20) + 1024));
        return -1;
    }
    char path[4096];
    int written = snprintf(path, sizeof path, "%s/windowsios-ram-XXXXXX", dir);
    if (written < 0 || (size_t)written >= sizeof path)
        return failure(err, cap, "RAM cache path too long.");
    int fd = mkstemp(path);
    if (fd < 0)
        return sys_failure(err, cap, "Cannot create the RAM cache file", errno);
    /* Keep a named vnode until the mapping exists: some iOS/APFS paths
       reject mapping a file which has already been unlinked. */
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) == -1 || reserve_file(fd, (off_t)file_bytes)) {
        int code = errno;
        close(fd);
        unlink(path);
        return sys_failure(err, cap,
                           "Cannot reserve storage for guest RAM; free space or choose less RAM", code);
    }
    void *map = map_file(fd, r->size, physical);
    if (map == MAP_FAILED) {
        int code = errno;
        close(fd);
        unlink(path);
        if (code == ENOMEM) {
            if (err && cap)
                snprintf(err, cap,
                         "Cannot map %llu MiB of disk-backed RAM: not enough virtual address space or "
                         "memory resources (errno %d). "
                         "Try less guest RAM. Large file mappings also need a build signed with "
                         "Extended Virtual Addressing.",
                         (unsigned long long)(r->size >> 20), code);
            errno = code;
            return -1;
        }
        return sys_failure(err, cap, "Cannot map disk-backed RAM; try less guest RAM", code);
    }
    /* As before, the open mapped file disappears when the VM exits. */
    if (unlink(path)) {
        int code = errno;
        munmap(map, r->size);
        close(fd);
        return sys_failure(err, cap, "Cannot unlink the mapped RAM cache file", code);
    }
    r->fd = fd;
    r->data = map;
    r->physical_bytes = physical;
    r->file_backed = 1;
    if (err && cap) err[0] = 0;
    return 0;
}

int win_ram_open(WinRam *r, uint64_t bytes, uint64_t available, int mode, const char *dir, char *err,
                 size_t cap) {
    *r = (WinRam){.fd = -1};
    if (err && cap) err[0] = 0;
    if (bytes < 128ull * 1048576 || bytes > MAX_RAM || bytes % 16384 || bytes > SIZE_MAX ||
        mode < WIN_RAM_AUTO || mode > WIN_RAM_FILE)
        return failure(err, cap, "Invalid guest RAM size or backing mode.");
    if (available < HEADROOM)
        return failure(err, cap, "Not enough host memory even with disk backing.");
    int fits = bytes <= available - HEADROOM;
    if (mode == WIN_RAM_PHYSICAL && !fits)
        return failure(err, cap, "Not enough physical memory. Lower the guest RAM size or choose Automatic.");
    r->size = (size_t)bytes;
    if (mode != WIN_RAM_FILE && fits) {
        r->data = mmap(NULL, r->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (r->data != MAP_FAILED) {
            r->physical_bytes = r->size;
            return 0;
        }
        r->data = NULL;
        if (mode == WIN_RAM_PHYSICAL)
            return sys_failure(err, cap, "Physical guest memory mapping failed", errno);
    }
    if (!dir || !*dir)
        return failure(err, cap, "A writable RAM cache directory is required.");
    struct statvfs fs;
    if (statvfs(dir, &fs))
        return sys_failure(err, cap, "Cannot check RAM cache storage", errno);
    uint64_t blocks = fs.f_bavail, unit = fs.f_frsize;
    uint64_t freebytes = unit && blocks > UINT64_MAX / unit ? UINT64_MAX : blocks * unit;

    /* For Automatic, keep a low-address RAM prefix anonymous when there is
       still room for JIT, GPU memory and the app. The remainder is ordinary
       file-backed RAM at the same contiguous guest address range. */
    if (mode == WIN_RAM_AUTO && !fits && available > HYBRID_HEADROOM) {
        size_t physical = (size_t)((available - HYBRID_HEADROOM) & ~(HYBRID_QUANTUM - 1));
        if (physical > HYBRID_MAX_PHYSICAL) physical = HYBRID_MAX_PHYSICAL;
        if (available >= HYBRID_HIGH_HEADROOM + HYBRID_HIGH_PHYSICAL)
            physical = HYBRID_HIGH_PHYSICAL;
        if (physical && physical < r->size &&
            open_backed(r, physical, dir, freebytes, err, cap) == 0)
            return 0;
    }
    return open_backed(r, 0, dir, freebytes, err, cap);
}

int win_ram_writeback(WinRam *r, size_t budget) {
    if (!r || !r->data || r->data == MAP_FAILED) {
        errno = EINVAL;
        return -1;
    }
    if (!r->file_backed)
        return 0;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || budget < (size_t)page) {
        errno = EINVAL;
        return -1;
    }
    budget -= budget % (size_t)page;
    size_t file_bytes = r->size - r->physical_bytes;
    size_t offset = r->writeback_offset, length = file_bytes - offset;
    if (length > budget)
        length = budget;
    /* MS_ASYNC lets the kernel reclaim clean file-backed pages under pressure.
     * Never MS_INVALIDATE/MADV_FREE: the guest can still read or write them. */
    int result;
    do {
        result = msync((char *)r->data + r->physical_bytes + offset, length, MS_ASYNC);
    } while (result == -1 && errno == EINTR);
    if (result)
        return -1;
    r->writeback_offset = offset + length == file_bytes ? 0 : offset + length;
    return 0;
}
