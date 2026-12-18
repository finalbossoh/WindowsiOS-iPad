/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef WIN_RAM_BACKING_H
#define WIN_RAM_BACKING_H
#include <stddef.h>
#include <stdint.h>
#define WIN_RAM_MAX_MIB (16u * 1024u)
enum { WIN_RAM_AUTO = 0, WIN_RAM_PHYSICAL = 1, WIN_RAM_FILE = 2 };
typedef struct {
    void *data;
    size_t size, physical_bytes, writeback_offset;
    int fd, file_backed;
} WinRam;
int win_ram_open(WinRam *r, uint64_t bytes, uint64_t available, int mode, const char *directory,
                 char *err, size_t errcap);
/* Request writeback of a bounded, rotating range, without invalidating pages.
 * Call from one background worker; stop/join it before win_ram_close(). */
int win_ram_writeback(WinRam *r, size_t budget);
void win_ram_close(WinRam *r);
#endif
