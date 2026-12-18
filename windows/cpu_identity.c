/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cpu_identity.h"

#include <stdio.h>
#include <string.h>

#ifdef __APPLE__
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#endif

/* Fallback for iPadOS builds that omit the SoC brand from sysctl. */
static const char *ipad_soc(const char *model) {
    static const struct {
        unsigned generation, first, last;
        const char *brand;
    } models[] = {
        {13, 1, 2, "Apple A14 Bionic"},
        {13, 4, 11, "Apple M1"},
        {13, 16, 17, "Apple M1"},
        {13, 18, 19, "Apple A14 Bionic"},
        {14, 1, 2, "Apple A15 Bionic"},
        {14, 3, 6, "Apple M2"},
        {14, 8, 11, "Apple M2"},
        {15, 3, 6, "Apple M3"},
        {15, 7, 8, "Apple A16"},
        {16, 1, 2, "Apple A17 Pro"},
        {16, 3, 6, "Apple M4"},
        {16, 8, 11, "Apple M4"},
        {17, 1, 4, "Apple M5"},
        {19, 1, 2, "Apple A20 Pro"},
    };
    unsigned generation, variant;
    char extra;
    if (sscanf(model, "iPad%u,%u%c", &generation, &variant, &extra) != 2) return NULL;
    for (size_t i = 0; i < sizeof models / sizeof models[0]; i++) {
        if (generation == models[i].generation && variant >= models[i].first &&
            variant <= models[i].last)
            return models[i].brand;
    }
    return NULL;
}

static int apple_soc_brand(const char *brand) {
    if (!brand || strlen(brand) < 8 || strncmp(brand, "Apple ", 6) != 0 ||
        (brand[6] != 'A' && brand[6] != 'M') || brand[7] < '0' || brand[7] > '9')
        return 0;
    for (const unsigned char *p = (const unsigned char *)brand; *p; p++)
        if (*p < 0x20 || *p > 0x7e) return 0;
    return 1;
}

static uint16_t frequency_mhz(uint64_t hz) {
    uint64_t mhz = hz / 1000000;
    return mhz <= UINT16_MAX ? (uint16_t)mhz : 0;
}

void win_cpu_identity_from_host(WinCpuIdentity *id, const char *brand, const char *model,
                                uint64_t max_hz, uint64_t current_hz) {
    memset(id, 0, sizeof *id);
    snprintf(id->model, sizeof id->model, "%s", model && *model ? model : "unknown");
    const char *name = apple_soc_brand(brand) ? brand : ipad_soc(id->model);
    if (!name && strcmp(id->model, "iPhone19,4") == 0) name = "Apple A20 Pro";
    snprintf(id->brand, sizeof id->brand, "%s", name ? name : "Apple ARM64");
    id->max_mhz = frequency_mhz(max_hz);
    id->current_mhz = frequency_mhz(current_hz);
}

#ifdef __APPLE__
static void host_string(const char *key, char *out, size_t size) {
    size_t count = size;
    if (sysctlbyname(key, out, &count, NULL, 0) != 0) out[0] = 0;
    out[size - 1] = 0;
}

static uint64_t host_frequency(const char *key) {
    uint64_t hz = 0;
    size_t count = sizeof hz;
    if (sysctlbyname(key, &hz, &count, NULL, 0) != 0 ||
        (count != sizeof(uint64_t) && count != sizeof(uint32_t))) return 0;
    return hz;
}
#endif

void win_cpu_identity_detect(WinCpuIdentity *id) {
    char brand[64] = "", model[32] = "";
    uint64_t max_hz = 0, current_hz = 0;
#ifdef __APPLE__
    host_string("machdep.cpu.brand_string", brand, sizeof brand);
#if TARGET_OS_IPHONE
    host_string("hw.machine", model, sizeof model);
#else
    host_string("hw.model", model, sizeof model);
#endif
    max_hz = host_frequency("hw.cpufrequency_max");
    current_hz = host_frequency("hw.cpufrequency");
#endif
    win_cpu_identity_from_host(id, brand, model, max_hz, current_hz);
}
