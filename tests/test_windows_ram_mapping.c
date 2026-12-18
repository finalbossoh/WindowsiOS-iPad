/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static void *fault_mmap(void *, size_t, int, int, int, off_t);
static int tracked_munmap(void *, size_t);
/* Exercise the real RAM allocator with deterministic kernel mapping failures.
 * All successful calls still map the actual backing file through mmap. */
#define mmap fault_mmap
#define munmap tracked_munmap
#include "../windows/ram_backing.c"
#undef mmap
#undef munmap

enum { NO_FAILURE, FAIL_WHOLE, FAIL_RESERVATION, FAIL_SECOND_CHUNK };
static int mode;
static unsigned whole_calls, reserve_calls, chunk_calls, release_calls;
static void *reservation;
static size_t reservation_size;
static size_t expected_prefix;

static void *fault_mmap(void *at, size_t bytes, int prot, int flags, int fd, off_t offset) {
    if (fd >= 0 && !(flags & MAP_FIXED)) {
        whole_calls++;
        if (mode != NO_FAILURE) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
    }
    if (fd < 0 && prot == PROT_NONE) {
        reserve_calls++;
        if (mode == FAIL_RESERVATION) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
    }
    if (fd >= 0 && (flags & MAP_FIXED)) {
        chunk_calls++;
        assert(reservation && (uintptr_t)at >= (uintptr_t)reservation);
        assert((uintptr_t)at - (uintptr_t)reservation == expected_prefix + (uint64_t)offset);
        assert(bytes <= RAM_MAP_CHUNK);
        if (mode == FAIL_SECOND_CHUNK && chunk_calls == 2) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
    }
    void *p = mmap(at, bytes, prot, flags, fd, offset);
    if (fd < 0 && prot == PROT_NONE && p != MAP_FAILED) {
        reservation = p;
        reservation_size = bytes;
    }
    return p;
}
static int tracked_munmap(void *at, size_t bytes) {
    if (at == reservation) {
        assert(bytes == reservation_size);
        release_calls++;
        reservation = NULL;
    }
    return munmap(at, bytes);
}
static void empty_directory(const char *path) {
    DIR *dir = opendir(path);
    assert(dir);
    struct dirent *entry;
    while ((entry = readdir(dir)))
        assert(!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."));
    closedir(dir);
}
static void reset_faults(int failure) {
    assert(!reservation);
    mode = failure;
    whole_calls = reserve_calls = chunk_calls = release_calls = 0;
    expected_prefix = 0;
}
int main(void) {
    char directory[] = "/tmp/henge-ram-map-XXXXXX";
    assert(mkdtemp(directory));
    char error[512];
    WinRam ram;
    const uint64_t bytes = 384ull << 20;
    assert(win_ram_open(&ram, 128ull << 20, 2ull << 30, WIN_RAM_AUTO, directory, error, sizeof error) ==
           0);
    assert(ram.data && !ram.file_backed && ram.fd == -1);
    win_ram_close(&ram);
    const uint64_t custom_size = 6ull << 30;
    assert(win_ram_open(&ram, custom_size, 8ull << 30, WIN_RAM_PHYSICAL, directory, error,
                        sizeof error) == 0);
    assert(ram.size == custom_size && !ram.file_backed);
    win_ram_close(&ram);
    assert(win_ram_open(&ram, custom_size, custom_size, WIN_RAM_PHYSICAL, directory, error,
                        sizeof error) == -1);
    assert(strstr(error, "Lower the guest RAM size"));
    assert(win_ram_open(&ram, bytes, 512ull << 20, WIN_RAM_AUTO, directory, error, sizeof error) == -1);
    assert(strstr(error, "Not enough host memory"));
    const uint64_t small = 128ull << 20;
    reset_faults(NO_FAILURE);
    assert(win_ram_open(&ram, small, 800ull << 20, WIN_RAM_AUTO, directory, error, sizeof error) == 0);
    assert(ram.data && ram.file_backed && ram.fd >= 0 && whole_calls == 1);
    uint8_t *mapped = ram.data;
    mapped[small - 1] = 0x61;
    uint8_t value = 0;
    assert(pread(ram.fd, &value, 1, small - 1) == 1 && value == 0x61);
    assert(win_ram_writeback(&ram, (size_t)small) == 0);
    win_ram_close(&ram);
    empty_directory(directory);
#ifndef __CYGWIN__
    reset_faults(NO_FAILURE);
    expected_prefix = 256u << 20;
    const size_t hybrid_size = 1024u << 20;
    assert(win_ram_open(&ram, hybrid_size, 1536ull << 20, WIN_RAM_AUTO, directory, error, sizeof error) == 0);
    assert(ram.file_backed && ram.physical_bytes == expected_prefix && reserve_calls == 1);
    uint8_t *hybrid = ram.data;
    hybrid[0] = 0x31;
    hybrid[expected_prefix - 1] = 0x92;
    hybrid[expected_prefix] = 0x76;
    hybrid[hybrid_size - 1] = 0x56;
    value = 0;
    assert(pread(ram.fd, &value, 1, 0) == 1 && value == 0x76);
    assert(lseek(ram.fd, 0, SEEK_END) == (off_t)(hybrid_size - expected_prefix));
    assert(win_ram_writeback(&ram, 16u << 20) == 0 && hybrid[expected_prefix - 1] == 0x92);
    win_ram_close(&ram);
    assert(release_calls == 1);
    empty_directory(directory);

    reset_faults(FAIL_WHOLE);
    int opened = win_ram_open(&ram, bytes, 1ull << 30, WIN_RAM_AUTO, directory, error, sizeof error);
    if (opened)
        fprintf(stderr, "Forced fallback failed: %s (whole=%u reserve=%u chunks=%u)\n", error,
                whole_calls, reserve_calls, chunk_calls);
    assert(opened == 0);
    assert(whole_calls == 1 && reserve_calls == 1 && chunk_calls == 2 && !release_calls);
    uint8_t *data = ram.data;
    data[0] = 0x12;
    data[RAM_MAP_CHUNK - 1] = 0x34;
    data[RAM_MAP_CHUNK] = 0x56;
    data[bytes - 1] = 0x78;
    uint8_t pair[2] = {0};
    assert(pread(ram.fd, pair, 2, RAM_MAP_CHUNK - 1) == 2 && pair[0] == 0x34 && pair[1] == 0x56);
    assert(win_ram_writeback(&ram, (size_t)bytes) == 0 && data[0] == 0x12 && data[bytes - 1] == 0x78);
    win_ram_close(&ram);
    assert(release_calls == 1 && ram.fd == -1 && !ram.data);
    empty_directory(directory);

    reset_faults(FAIL_SECOND_CHUNK);
    assert(win_ram_open(&ram, bytes, 2ull << 30, WIN_RAM_FILE, directory, error, sizeof error) == -1);
    assert(whole_calls == 1 && chunk_calls == 2 && release_calls == 1 && !reservation);
    assert(strstr(error, "384 MiB") && strstr(error, "virtual address space") &&
           strstr(error, "errno 12"));
    win_ram_close(&ram);
    empty_directory(directory);

#else
    /* MSYS/Cygwin cannot replace part of an anonymous reservation with a file
     * mapping (EINVAL). Linux and Darwin CI exercise the real fixed mappings. */
    puts("SKIP: real MAP_FIXED chunk replacement on MSYS/Cygwin; covered by Linux/Darwin CI");
#endif
    reset_faults(FAIL_RESERVATION);
    assert(win_ram_open(&ram, bytes, 2ull << 30, WIN_RAM_FILE, directory, error, sizeof error) == -1);
    assert(whole_calls == 1 && reserve_calls == 1 && !chunk_calls && !release_calls);
    assert(strstr(error, "384 MiB") && strstr(error, "virtual address space") &&
           strstr(error, "errno 12"));
    win_ram_close(&ram);
    empty_directory(directory);
    assert(rmdir(directory) == 0);
#ifdef __CYGWIN__
    puts("PASS: ENOMEM reservation failure reports address-space limits and removes the backing file");
#else
    puts("PASS: ENOMEM chunk fallback preserves file offsets; partial failures clean mappings/files; "
         "address-space errors are explicit");
#endif
    return 0;
}
