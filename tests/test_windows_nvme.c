/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "nvme.h"
#include "gicv3.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAM_BASE UINT64_C(0x40000000)
#define ECAM_BASE UINT64_C(0x4010000000)
#define MMIO_BASE UINT64_C(0x10000000)
#define HIGH_BASE UINT64_C(0x8000000000)
static uint8_t memory[64u << 10];
static uint8_t code_pages[sizeof memory / (1 << HV_TLB_PAGE_BITS)];
static uint8_t image[1u << 20];
static unsigned writes;
static unsigned flushes;
static int flush_error;
static uint32_t io_flags;
static const void *last_write_source;
static int read_spans, write_spans, dma_writes;
static uint64_t dma_bytes;
static unsigned msi_count;
__thread unsigned hv_dev_lock_depth;
static pthread_mutex_t io_gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t io_condition = PTHREAD_COND_INITIALIZER;
static int hold_disk, in_disk;

void hv_dev_lock(HvMachine *m) {
    assert(pthread_mutex_lock(&m->dev_mu) == 0);
    hv_dev_lock_depth++;
}

void hv_dev_unlock(HvMachine *m) {
    assert(hv_dev_lock_depth);
    hv_dev_lock_depth--;
    assert(pthread_mutex_unlock(&m->dev_mu) == 0);
}

HvRam *hv_ram_lookup(HvMachine *m, uint64_t pa) {
    return pa - m->ram[0].pa < m->ram[0].size ? &m->ram[0] : NULL;
}

int hv_phys_read(HvMachine *m, uint64_t pa, void *buf, unsigned len) {
    HvRam *ram = hv_ram_lookup(m, pa);
    if (!ram || len > ram->size - (pa - ram->pa)) return -1;
    memcpy(buf, ram->host + (pa - ram->pa), len);
    return 0;
}

int hv_phys_write(HvMachine *m, uint64_t pa, const void *buf, unsigned len) {
    HvRam *ram = hv_ram_lookup(m, pa);
    if (!ram || len > ram->size - (pa - ram->pa) || ram->readonly) return -1;
    memcpy(ram->host + (pa - ram->pa), buf, len);
    return 0;
}

int hv_disk_read(HvDisk *disk, uint64_t off, void *buf, uint64_t len) {
    assert(off <= disk->size && len <= disk->size - off);
    memcpy(buf, image + off, len);
    return 0;
}

int hv_disk_readv(HvDisk *disk, uint64_t off, struct iovec *spans, int count) {
    read_spans = count;
    for (int i = 0; i < count; i++) {
        hv_disk_read(disk, off, spans[i].iov_base, spans[i].iov_len);
        off += spans[i].iov_len;
    }
    return 0;
}

void hv_dma_written(HvMachine *m, uint64_t pa, uint64_t len) {
    HvRam *ram = hv_ram_lookup(m, pa);
    assert(ram && len <= ram->size - (pa - ram->pa));
    dma_writes++;
    dma_bytes += len;
}

int hv_disk_write(HvDisk *disk, uint64_t off, const void *buf, uint64_t len) {
    assert(off <= disk->size && len <= disk->size - off);
    if (hold_disk) {
        assert(!hv_dev_lock_depth);
        pthread_mutex_lock(&io_gate);
        in_disk = 1;
        pthread_cond_signal(&io_condition);
        while (hold_disk) pthread_cond_wait(&io_condition, &io_gate);
        pthread_mutex_unlock(&io_gate);
    }
    writes++;
    last_write_source = buf;
    memcpy(image + off, buf, len);
    return 0;
}

int hv_disk_writev(HvDisk *disk, uint64_t off, struct iovec *spans, int count) {
    write_spans = count;
    for (int i = 0; i < count; i++) {
        hv_disk_write(disk, off, spans[i].iov_base, spans[i].iov_len);
        off += spans[i].iov_len;
    }
    return 0;
}

int hv_disk_flush(HvDisk *disk) { (void)disk; flushes++; return flush_error; }

int hv_machine_add_mmio(HvMachine *m, uint64_t pa, uint64_t size, void *opaque,
                        uint64_t (*read)(void *, uint64_t, unsigned),
                        void (*write)(void *, uint64_t, uint64_t, unsigned), const char *name) {
    m->mmio[m->nmmio++] = (HvMmio){pa, size, opaque, read, write, name, 0};
    return 0;
}

void hv_gicv3_set_irq(HvGic *g, int irq, int level) { (void)g; (void)irq; (void)level; }
void hv_gicv3_pend(HvGic *g, int irq) {
    (void)g;
    assert(irq == 83 && hv_dev_lock_depth);
    msi_count++;
}
void hv_gicv3_its_msi(HvGicIts *its, uint32_t device, uint32_t event) {
    (void)its; (void)device; (void)event;
}

static void prepare_command(uint16_t entry, uint8_t opcode, uint64_t lba, uint32_t bytes,
                            uint64_t prp1, uint64_t prp2) {
    uint8_t *command = memory + entry * 64;
    uint32_t nsid = 1, nlb = (bytes / 512 - 1) | io_flags;
    memset(command, 0, 64);
    command[0] = opcode;
    memcpy(command + 4, &nsid, sizeof nsid);
    memcpy(command + 24, &prp1, sizeof prp1);
    memcpy(command + 32, &prp2, sizeof prp2);
    memcpy(command + 40, &lba, sizeof lba);
    memcpy(command + 48, &nlb, sizeof nlb);
}

static unsigned submit(HvNvme *nv, uint8_t opcode, uint64_t lba, uint32_t bytes,
                       uint64_t prp1, uint64_t prp2) {
    uint16_t entry = nv->sq[1].tail;
    prepare_command(entry, opcode, lba, bytes, prp1, prp2);
    uint16_t completion = nv->cq[1].tail;
    nv->pci.bar_write(&nv->pci, 0, 0x1008, (entry + 1) % nv->sq[1].size, 4);
    assert(nv->cq[1].tail == (completion + 1) % nv->cq[1].size);
    uint16_t status;
    memcpy(&status, memory + 4096 + completion * 16 + 14, sizeof status);
    return status >> 1;
}

static uint64_t other_bar_read(HvPciDev *dev, int bar, uint64_t off, unsigned size) {
    assert(hv_dev_lock_depth && bar == 0 && off == 0 && size == 4);
    (void)dev;
    return 0x12345678u;
}

typedef struct Doorbell {
    HvMmio *window;
    uint16_t tail;
} Doorbell;

static void *ring_doorbell(void *opaque) {
    Doorbell *doorbell = opaque;
    HvMmio *window = doorbell->window;
    window->write(window->opaque, 0x1008, doorbell->tail, 4);
    assert(!hv_dev_lock_depth);
    return NULL;
}

static void test_independent_mmio(HvNvme *nv, HvPcie *bus) {
    HvMachine *m = nv->m;
    HvMmio *ecam = &m->mmio[0];
    HvMmio *window = &m->mmio[1];
    HvMmio *high = &m->mmio[2];
    assert(!ecam->self_locked && window->self_locked && high->self_locked);
    uint64_t cfg = (uint64_t)nv->pci.slot << 15;
    ecam->write(bus, cfg + 0x10, MMIO_BASE, 4);
    ecam->write(bus, cfg + 0x14, 0, 4);
    ecam->write(bus, cfg + 4, 6, 2);
    assert(window->read(bus, 8, 4) == nv->vs);

    /* Independent BAR decoding works in both PCI windows. */
    ecam->write(bus, cfg + 0x10, 0, 4);
    ecam->write(bus, cfg + 0x14, HIGH_BASE >> 32, 4);
    assert(high->read(bus, 8, 4) == nv->vs);
    ecam->write(bus, cfg + 0x10, MMIO_BASE, 4);
    ecam->write(bus, cfg + 0x14, 0, 4);

    HvPciDev other = {0};
    hv_pci_init(&other, 0x1af4, 0x1050, 0x03000000, 0x1af4, 0x1100);
    hv_pci_add_bar(&other, 0, 4096, 0);
    other.bar_read = other_bar_read;
    assert(hv_pcie_attach(bus, &other) >= 0);
    uint64_t other_cfg = (uint64_t)other.slot << 15;
    ecam->write(bus, other_cfg + 0x10, MMIO_BASE + 0x8000, 4);
    ecam->write(bus, other_cfg + 4, 6, 2);

    /* A PRP list must come from RAM, even when its address maps to PCI. */
    assert(submit(nv, 1, 0, 12288, RAM_BASE + 0x4000, MMIO_BASE + 0x8000) == 4);
    hv_pcie_set_msi_doorbell(bus, 0x08080040u);
    nv->cq[1].ien = 1;
    nv->cq[1].irq_vec = 1;
    window->write(bus, 0x2010, 0x08080040u, 4);
    window->write(bus, 0x2018, 83, 4);
    ecam->write(bus, cfg + nv->pci.msix_cap + 2, 0x8000, 2);
    uint16_t entry = nv->sq[1].tail;
    uint16_t completion = nv->cq[1].tail;
    prepare_command(entry, 1, 0, 512, RAM_BASE + 0x4000, 0);
    Doorbell bell = {window, (uint16_t)((entry + 1) % nv->sq[1].size)};
    hold_disk = 1;
    pthread_t t;
    assert(pthread_create(&t, NULL, ring_doorbell, &bell) == 0);
    pthread_mutex_lock(&io_gate);
    while (!in_disk) pthread_cond_wait(&io_condition, &io_gate);
    pthread_mutex_unlock(&io_gate);

    /* The disk is blocked. A different PCI device and its interrupt/config
     * logic can still acquire the shared lock and make progress. */
    assert(hv_dev_try_lock(m));
    assert(window->read(bus, 0x8000, 4) == 0x12345678u);
    assert(window->read(bus, 8, 4) == UINT64_MAX);
    assert(window->read(bus, 0x200c, 4) == 1); /* MSI-X table still accessible */
    hv_dev_unlock(m);
    pthread_mutex_lock(&io_gate);
    hold_disk = 0;
    pthread_cond_signal(&io_condition);
    pthread_mutex_unlock(&io_gate);
    pthread_join(t, NULL);
    assert(nv->cq[1].tail == (completion + 1) % nv->cq[1].size);
    uint16_t status;
    memcpy(&status, memory + 4096 + completion * 16 + 14, sizeof status);
    assert(status >> 1 == 0);
    assert(nv->pci.msix_pba == 2 && msi_count == 0);
    window->write(bus, 0x201c, 0, 4);
    assert(nv->pci.msix_pba == 0 && msi_count == 1);
    bus->dev[other.slot] = NULL;
}

int main(void) {
    static HvMachine machine;
    pthread_mutexattr_t attr;
    assert(pthread_mutexattr_init(&attr) == 0);
    assert(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) == 0);
    assert(pthread_mutex_init(&machine.dev_mu, &attr) == 0);
    pthread_mutexattr_destroy(&attr);
    machine.ram[0] = (HvRam){.pa = RAM_BASE, .size = sizeof memory, .host = memory, .code_pages = code_pages};
    HvPcie *bus = hv_pcie_create(&machine, NULL, ECAM_BASE, 1u << 20, MMIO_BASE, 1u << 20, 35);
    assert(bus);
    hv_pcie_add_high_mmio(bus, HIGH_BASE, 1u << 20);
    HvDisk disk = {.size = sizeof image};
    HvNvme *nv = hv_nvme_create(&machine, bus, &disk, "NVME-TEST");
    assert(nv);
    nv->csts = 1;
    nv->sq[1] = (HvNvmeSq){.pa = RAM_BASE, .size = 16, .cqid = 1, .valid = 1};
    nv->cq[1] = (HvNvmeCq){.pa = RAM_BASE + 4096, .size = 16, .valid = 1};

    memset(memory + 0x4000, 0x51, 4096);
    memset(memory + 0x5000, 0x52, 4096);
    memset(memory + 0x7000, 0x73, 4096);
    assert(submit(nv, 1, 0, 4096, RAM_BASE + 0x4000, 0) == 0);
    assert(last_write_source == memory + 0x4000 && !nv->io_buf);
    assert(memcmp(image, memory + 0x4000, 4096) == 0);

    assert(submit(nv, 1, 0, 8192, RAM_BASE + 0x4000, RAM_BASE + 0x5000) == 0);
    assert(last_write_source == memory + 0x4000 && !nv->io_buf);
    assert(memcmp(image, memory + 0x4000, 8192) == 0);

    assert(submit(nv, 2, 0, 8192, RAM_BASE + 0x8000, RAM_BASE + 0x9000) == 0);
    assert(read_spans == 1 && dma_writes == 1 && dma_bytes == 8192 && !nv->io_buf);
    assert(memcmp(image, memory + 0x8000, 8192) == 0);

    assert(submit(nv, 1, 0, 8192, RAM_BASE + 0x4000, RAM_BASE + 0x7000) == 0);
    assert(write_spans == 2 && !nv->io_buf);
    assert(memcmp(image, memory + 0x4000, 4096) == 0);
    assert(memcmp(image + 4096, memory + 0x7000, 4096) == 0);
    assert(submit(nv, 2, 0, 8192, RAM_BASE + 0x8000, RAM_BASE + 0xa000) == 0);
    assert(read_spans == 2 && dma_writes == 3 && dma_bytes == 16384);
    assert(memcmp(image, memory + 0x8000, 4096) == 0);
    assert(memcmp(image + 4096, memory + 0xa000, 4096) == 0);

    const uint64_t prp_list[] = {RAM_BASE + 0x7000, RAM_BASE + 0xb000};
    memcpy(memory + 0x5000, prp_list, sizeof prp_list);
    memset(memory + 0xb000, 0x8a, 4096);
    assert(submit(nv, 1, 0, 12288, RAM_BASE + 0x4000, RAM_BASE + 0x5000) == 0);
    assert(write_spans == 3 && !nv->io_buf);
    assert(memcmp(image, memory + 0x4000, 4096) == 0);
    assert(memcmp(image + 4096, memory + 0x7000, 4096) == 0);
    assert(memcmp(image + 8192, memory + 0xb000, 4096) == 0);

    /* A list that begins on its final entry chains to a second list.
       The first data span begins partway through a page. */
    const uint64_t next_list = RAM_BASE + 0x3000;
    const uint64_t read_list[] = {RAM_BASE + 0xc000, RAM_BASE + 0xe000, RAM_BASE + 0xf000};
    memcpy(memory + 0x2ff8, &next_list, 8);
    memcpy(memory + 0x3000, read_list, sizeof read_list);
    assert(submit(nv, 2, 0, 12288, RAM_BASE + 0x8800, RAM_BASE + 0x2ff8) == 0);
    assert(read_spans == 3 && dma_bytes == 28672);
    assert(!memcmp(image, memory + 0x8800, 2048));
    assert(!memcmp(image + 2048, memory + 0xc000, 4096));
    assert(!memcmp(image + 6144, memory + 0xe000, 6144));

    machine.watch_pa = RAM_BASE + 0x8010;
    read_spans = 0;
    assert(submit(nv, 2, 0, 512, RAM_BASE + 0x8000, 0) == 0);
    assert(read_spans == 0 && !memcmp(image, memory + 0x8000, 512));
    machine.watch_pa = 0;
    code_pages[8] = 1;
    assert(submit(nv, 2, 0, 512, RAM_BASE + 0x8000, 0) == 0);
    assert(read_spans == 0 && !memcmp(image, memory + 0x8000, 512));
    code_pages[8] = 0;

    unsigned before = writes;
    const unsigned zero_bytes = (128u << 10) + 512;
    memset(image, 0xff, sizeof image);
    assert(submit(nv, 8, 1, zero_bytes, 0, 0) == 0);
    assert(writes - before == 3);
    assert(image[511] == 0xff && image[512 + zero_bytes] == 0xff);
    for (unsigned i = 512; i < 512 + zero_bytes; i++) assert(image[i] == 0);
    assert(submit(nv, 8, sizeof image / 512 - 1, 1024, 0, 0) == 0x80);
    assert(writes - before == 3);

    /* The recovery volume must remain readable and immutable. */
    disk.readonly = 1;
    nv->sq[0] = (HvNvmeSq){.pa = RAM_BASE + 0x2000, .size = 16, .cqid = 0, .valid = 1};
    nv->cq[0] = (HvNvmeCq){.pa = RAM_BASE + 0x3000, .size = 16, .valid = 1};
    uint8_t *identify = memory + 0x2000;
    memset(identify, 0, 64);
    identify[0] = 6; /* Identify Namespace */
    identify[4] = 1;
    uint64_t data_pa = RAM_BASE + 0x4000;
    memcpy(identify + 24, &data_pa, sizeof data_pa);
    nv->pci.bar_write(&nv->pci, 0, 0x1000, 1, 4);
    assert(nv->cq[0].tail == 1 && memory[0x4000 + 99] == 1);
    identify += 64;
    memcpy(identify, memory + 0x2000, 64);
    identify[40] = 1; /* Identify Controller */
    nv->pci.bar_write(&nv->pci, 0, 0x1000, 2, 4);
    assert(nv->cq[0].tail == 2 && memory[0x4000 + 531] == 5);
    assert(submit(nv, 1, 0, 512, data_pa, 0) == 0x20);
    assert(submit(nv, 8, 0, 512, 0, 0) == 0x20);
    assert(submit(nv, 2, 0, 512, data_pa, 0) == 0);
    assert(writes - before == 3 && !memcmp(image, memory + 0x4000, 512));
    disk.readonly = 0;
    disk.external = 1;
    io_flags = 1u << 30; /* FUA */
    assert(submit(nv, 1, 0, 512, data_pa, 0) == 0 && flushes == 1);
    assert(submit(nv, 8, 0, 512, 0, 0) == 0 && flushes == 2);
    flush_error = -1;
    assert(submit(nv, 1, 0, 512, data_pa, 0) == 4 && flushes == 3);
    io_flags = 0;
    assert(submit(nv, 1, 0, 512, data_pa, 0) == 0 && flushes == 3);
    test_independent_mmio(nv, bus);
    int slot = nv->pci.slot;
    hv_nvme_destroy(nv);
    assert(!bus->dev[slot]);
    free(bus);
    pthread_mutex_destroy(&machine.dev_mu);
    puts("PASS: NVMe direct reads, chained PRPs, writes, zeroing, read-only media, external FUA and independent PCI I/O");
    return 0;
}
