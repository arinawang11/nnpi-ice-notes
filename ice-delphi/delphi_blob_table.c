#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

static void flush_range(void *p, size_t len) {
    uintptr_t a = (uintptr_t)p & ~63ULL;
    uintptr_t end = (uintptr_t)p + len;
    __sync_synchronize();
    for (; a < end; a += 64) __builtin_ia32_clflush((void *)a);
    __sync_synchronize();
}

static uint64_t virt_to_phys(void *vaddr) {
    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0) return 0;
    uint64_t val = 0;
    off_t off = ((uintptr_t)vaddr / 4096ULL) * 8ULL;
    if (pread(fd, &val, 8, off) != 8) { close(fd); return 0; }
    close(fd);
    if (!(val & (1ULL << 63))) return 0;
    return ((val & ((1ULL << 55) - 1)) * 4096ULL) + ((uintptr_t)vaddr & 4095ULL);
}

static inline uint32_t r32(volatile uint8_t *base, uint32_t off) { return *(volatile uint32_t *)(base + off); }
static inline void w32(volatile uint8_t *base, uint32_t off, uint32_t val) { *(volatile uint32_t *)(base + off) = val; }

static void pci_set_cmd(uint16_t cmd) {
    int fd = open("/sys/bus/pci/devices/0000:00:0a.0/config", O_WRONLY);
    if (fd < 0) return;
    ssize_t n = pwrite(fd, &cmd, 2, 4); (void)n;
    close(fd);
}

static void af_flr_reset(void) {
    int fd = open("/sys/bus/pci/devices/0000:00:0a.0/reset", O_WRONLY);
    if (fd < 0) return;
    ssize_t n = write(fd, "1\n", 2); (void)n;
    close(fd);
    usleep(8000);
    pci_set_cmd(0x0006);
}

static void ice0_power_on(volatile uint8_t *bar0) {
    w32(bar0, 0x00, 0x00000010);
    for (int i = 0; i < 100; i++) {
        if (r32(bar0, 0x10) & 0x10) break;
        usleep(1000);
    }
}

static uint32_t crd_val(uint32_t num_credits, uint32_t stream_id, uint32_t state_id, uint32_t last_in) {
    return ((num_credits & 0xffffU) << 16) |
           ((stream_id & 0x3fU) << 10) |
           ((state_id & 0xffU) << 2) |
           ((last_in & 1U) << 1) |
           1U;
}

static void probe_chunk(volatile uint8_t *bar0, uint64_t pt1_pa, uint8_t *blob, int start_idx, int end_idx) {
    memset(blob, 0, 4096);
    uint32_t *bw = (uint32_t *)blob;
    for (int i = start_idx; i < end_idx; i++) {
        if (i == 0) continue;
        bw[i] = 0x00200000U | (uint32_t)(i << 4);
    }
    flush_range(blob, 4096);

    af_flr_reset();
    ice0_power_on(bar0);
    volatile uint8_t *ice0 = bar0 + 0x100000;

    w32(ice0, 0x9104, 0); w32(ice0, 0x9108, 0); w32(ice0, 0x9100, 0xff);
    w32(ice0, 0x9384, 0); w32(ice0, 0x9388, 0); w32(ice0, 0x9380, 0xffffffff);

    w32(ice0, 0x1000, 1);
    uint32_t pt_base = (uint32_t)(pt1_pa >> 12);
    for (int a = 0; a < 4; a++) {
        uint32_t base = 0x1400 + a * 0x80;
        w32(ice0, base + 0x00, 0x0000ffff);
        w32(ice0, base + 0x04, pt_base);
        w32(ice0, base + 0x00, 0x0000ffff);
    }

    w32(ice0, 0x9604, 0x00200000);
    w32(ice0, 0x9608, 0);
    w32(ice0, 0x9610, 0);
    w32(ice0, 0x9474, 0x00200000);
    w32(ice0, 0x9478, 0);
    w32(ice0, 0x947c, 1);
    w32(ice0, 0x9600, (212U << 16) | 2U);

    for (uint32_t o = 0x9484; o <= 0x9498; o += 4) w32(ice0, o, 1);
    w32(ice0, 0x9408, (0U << 16) | (1U << 8) | 1U);
    w32(ice0, 0x9400, crd_val(64, 0, 0, 1));
    w32(ice0, 0x9400, crd_val(64, 1, 0, 1));
    w32(ice0, 0x9400, crd_val(64, 3, 0, 0));
    usleep(4000);

    printf("CHUNK [%d..%d) F=%08x HUB=%08x:\n", start_idx, end_idx, r32(ice0, 0x1040), r32(ice0, 0x0108));
    for (uint32_t off = 0; off < 0x380; off += 4) {
        uint32_t v = r32(ice0, 0x9000 + off);
        if ((v & 0xfff00000U) == 0x00200000U) {
            int idx = (int)((v & 0xffffU) >> 4);
            printf("  0x9%03x <- b[0x%03x] (idx=%d)\n", off, idx * 4, idx);
        }
    }
    fflush(stdout);
}

int main(void) {
    pci_set_cmd(0x0006);
    int fd = open("/sys/bus/pci/devices/0000:00:0a.0/resource0", O_RDWR | O_SYNC);
    if (fd < 0) return 1;
    volatile uint8_t *bar0 = mmap(NULL, 0x800000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (bar0 == MAP_FAILED) return 1;

    uint32_t *pt1 = NULL, *pt2 = NULL;
    uint8_t *blob = NULL;
    if (posix_memalign((void **)&pt1, 4096, 4096)) return 1;
    if (posix_memalign((void **)&pt2, 4096, 4096)) return 1;
    if (posix_memalign((void **)&blob, 4096, 4096)) return 1;
    memset(pt1, 0, 4096); memset(pt2, 0, 4096); memset(blob, 0, 4096);
    mlock(pt1, 4096); mlock(pt2, 4096); mlock(blob, 4096);

    uint64_t pt1_pa = virt_to_phys(pt1);
    uint64_t pt2_pa = virt_to_phys(pt2);
    pt2[512] = (uint32_t)(virt_to_phys(blob) >> 12) | (1U << 31) | (1U << 30) | (1U << 29);
    pt1[0]   = (uint32_t)(pt2_pa >> 12) | (1U << 28);
    flush_range(pt2, 4096); flush_range(pt1, 4096);

    probe_chunk(bar0, pt1_pa, blob, 1, 64);
    probe_chunk(bar0, pt1_pa, blob, 64, 128);
    probe_chunk(bar0, pt1_pa, blob, 128, 192);
    probe_chunk(bar0, pt1_pa, blob, 192, 212);

    af_flr_reset();
    munmap((void *)bar0, 0x800000);
    close(fd);
    pci_set_cmd(0x0000);
    return 0;
}