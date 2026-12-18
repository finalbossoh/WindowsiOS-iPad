/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "acpi.h"
#include "sysreg.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t anchor[24];
static uint8_t *tables;
static uint32_t tables_len;

int hv_fw_cfg_add_file(HvFwCfg *fw, const char *name, const void *data, uint32_t len) {
    (void)fw;
    if (strcmp(name, "etc/smbios/smbios-anchor") == 0) {
        assert(len == sizeof anchor);
        memcpy(anchor, data, len);
    } else if (strcmp(name, "etc/smbios/smbios-tables") == 0) {
        assert(!tables);
        tables = malloc(len);
        assert(tables);
        memcpy(tables, data, len);
        tables_len = len;
    }
    return 0;
}

static uint16_t read16(const uint8_t *p) {
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static const char *smbios_string(const uint8_t *record, unsigned index) {
    assert(index);
    const char *p = (const char *)record + record[1];
    for (unsigned i = 1; i < index; i++) {
        assert(*p);
        p += strlen(p) + 1;
    }
    return p;
}

static void verify_processor(const WinCpuIdentity *id, int ncpus) {
    hv_acpi_build_and_register(NULL, ncpus, UINT64_C(8) << 30, 0, 0, id);
    assert(tables && tables_len);
    assert(memcmp(anchor, "_SM3_", 5) == 0 && anchor[6] == sizeof anchor);
    unsigned checksum = 0;
    for (size_t i = 0; i < sizeof anchor; i++) checksum += anchor[i];
    assert((checksum & 255) == 0);
    uint32_t size;
    memcpy(&size, anchor + 12, sizeof size);
    assert(size == tables_len);

    const uint8_t *record = tables;
    const uint8_t *end = tables + tables_len;
    unsigned processors = 0;
    int found_end = 0;
    while (record < end) {
        assert(end - record >= 4 && record[1] >= 4 && record[1] <= end - record);
        const uint8_t *next = record + record[1];
        while (end - next >= 2 && (next[0] || next[1])) next++;
        assert(end - next >= 2);
        if (record[0] == 4) {
            assert(record[1] == 42);
            uint64_t processor_id;
            memcpy(&processor_id, record + 8, sizeof processor_id);
            assert(processor_id == HV_GUEST_MIDR);
            assert(strcmp(smbios_string(record, record[7]), "Apple Inc.") == 0);
            assert(strcmp(smbios_string(record, record[16]), id->brand) == 0);
            assert(read16(record + 0x14) == id->max_mhz);
            assert(read16(record + 0x16) == id->current_mhz);
            assert(record[0x23] == ncpus && record[0x24] == ncpus && record[0x25] == ncpus);
            processors++;
        }
        if (record[0] == 127) found_end = 1;
        record = next + 2;
    }
    assert(processors == 1 && found_end && record == end);
    free(tables);
    tables = NULL;
}

int main(void) {
    WinCpuIdentity id;
    win_cpu_identity_from_host(&id, "Apple processor", "iPad16,6", 0, 0);
    assert(strcmp(id.brand, "Apple M4") == 0 && strcmp(id.model, "iPad16,6") == 0);
    assert(!id.max_mhz && !id.current_mhz);
    verify_processor(&id, 8);
    win_cpu_identity_from_host(&id, "Apple M3 Pro", "Mac15,6", 4000000000, 2800000000);
    assert(strcmp(id.brand, "Apple M3 Pro") == 0 && id.max_mhz == 4000 && id.current_mhz == 2800);
    verify_processor(&id, 4);
    win_cpu_identity_from_host(&id, "", "iPad14,8", 0, 0);
    assert(strcmp(id.brand, "Apple M2") == 0);
    win_cpu_identity_from_host(&id, NULL, "iPad17,2", 0, 0);
    assert(strcmp(id.brand, "Apple M5") == 0);
    win_cpu_identity_from_host(&id, "Apple\n", "iPad99,99", UINT64_MAX, 0);
    assert(strcmp(id.brand, "Apple ARM64") == 0 && !id.max_mhz);
    verify_processor(&id, 2);
    puts("PASS: host Apple processor detection, SMBIOS CPU name, topology, clock and MIDR");
    return 0;
}
