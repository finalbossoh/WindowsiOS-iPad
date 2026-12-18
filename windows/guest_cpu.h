/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef WIN_GUEST_CPU_H
#define WIN_GUEST_CPU_H

#include "machine.h"

enum { WIN_CPU_MIN = 2, WIN_CPU_DEFAULT = 4 };

/* Leave scheduling room for the display and host work. This is a thread
   budget, not a request to pin guest threads to particular host cores. */
static inline int win_cpu_limit(unsigned long active) {
    if (active <= WIN_CPU_MIN) return WIN_CPU_MIN;
    return active > HV_MAX_CPUS ? HV_MAX_CPUS : (int)active - 1;
}

static inline int win_cpu_count(long requested, unsigned long active) {
    int limit = win_cpu_limit(active);
    if (requested < WIN_CPU_MIN || requested > HV_MAX_CPUS) requested = WIN_CPU_DEFAULT;
    return requested > limit ? limit : (int)requested;
}

/* The primary services virtual I/O at a regular cadence. Secondaries need
   periodic exits for their own timer events, with a slower safety heartbeat
   for unanticipated host work. Architectural interrupts still kick directly. */
static inline uint32_t win_cpu_kick_mask(const HvMachine *m, uint64_t now, int service, int heartbeat) {
    if (heartbeat) return (UINT32_C(1) << m->ncpus) - 1;
    uint32_t mask = service ? 1u : 0;
    for (int i = 0; i < m->ncpus; i++) {
        uint64_t due = __atomic_load_n(&m->percpu[i].timer_deadline, __ATOMIC_ACQUIRE);
        if (due && now >= due) mask |= UINT32_C(1) << i;
    }
    return mask;
}

#endif
