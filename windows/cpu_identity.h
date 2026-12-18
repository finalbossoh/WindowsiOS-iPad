/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef WIN_CPU_IDENTITY_H
#define WIN_CPU_IDENTITY_H

#include <stdint.h>

typedef struct WinCpuIdentity {
    char brand[64];
    char model[32];
    uint16_t max_mhz;
    uint16_t current_mhz;
} WinCpuIdentity;

void win_cpu_identity_from_host(WinCpuIdentity *id, const char *brand,
                                const char *model, uint64_t max_hz,
                                uint64_t current_hz);
void win_cpu_identity_detect(WinCpuIdentity *id);

#endif
