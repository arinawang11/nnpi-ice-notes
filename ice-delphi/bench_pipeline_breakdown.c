#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

#define ICE_OFF(i) (0x100000U + ((uint32_t)(i) * 0x40000U))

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

static void fast_power_cycle_4(volatile uint8_t *bar0) {
    w32(bar0, 0x00, 0x00);
    for (int i = 0; i < 50000; i++) {
        if ((r32(bar0, 0x10) & 0xf0) == 0) break;
        for (volatile int d = 0; d < 20; d++) {}
    }
    uint32_t masks[4] = { 0x10, 0x30, 0x70, 0xf0 };
    for (int c = 0; c < 4; c++) {
        w32(bar0, 0x00, masks[c]);
        for (int i = 0; i < 50000; i++) {
            if ((r32(bar0, 0x10) & masks[c]) == masks[c]) break;
            for (volatile int d = 0; d < 20; d++) {}
        }
    }
}

static void fast_power_cycle_4_all(volatile uint8_t *bar0) {
    /* Compare step-by-step ramp vs single 0xf0 (safe only on already-probed ICE0..3) */
    w32(bar0, 0x00, 0x00);
    for (int i = 0; i < 50000; i++) {
        if ((r32(bar0, 0x10) & 0xf0) == 0) break;
        for (volatile int d = 0; d < 10; d++) {}
    }
    w32(bar0, 0x00, 0xf0);
    for (int i = 0; i < 50000; i++) {
        if ((r32(bar0, 0x10) & 0xf0) == 0xf0) break;
        for (volatile int d = 0; d < 10; d++) {}
    }
}

static uint32_t crd_val(uint32_t num_credits, uint32_t stream_id, uint32_t state_id, uint32_t last_in) {
    return ((num_credits & 0xffffU) << 16) |
           ((stream_id & 0x3fU) << 10) |
           ((state_id & 0xffU) << 2) |
           ((last_in & 1U) << 1) |
           1U;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void init_ice_mmu(volatile uint8_t *ice, uint64_t pt1_pa) {
    w32(ice, 0x9104, 0); w32(ice, 0x9108, 0); w32(ice, 0x9100, 0xff);
    w32(ice, 0x9384, 0); w32(ice, 0x9388, 0); w32(ice, 0x9380, 0xffffffff);
    w32(ice, 0x1000, 1);
    uint32_t pt_base = (uint32_t)(pt1_pa >> 12);
    for (int a = 0; a < 4; a++) {
        uint32_t base = 0x1400 + a * 0x80;
        w32(ice, base + 0x00, 0x0000ffff);
        w32(ice, base + 0x04, pt_base);
        w32(ice, base + 0x00, 0x0000ffff);
    }
}

static void fill_fp16_blob(uint32_t *b, uint32_t vaB, uint32_t vaA, uint32_t vaC) {
    memset(b, 0, 4096);
    b[0] = (1U << 24) | (0x7U << 20) | (0U << 16) | (4U << 8) | 1U;
    b[1] = 1; b[2] = 0x0203;
    b[40] = vaB; b[41] = 4096; b[42] = 0x01000001; b[43] = 0; b[44] = 4096; b[45] = (2U << 24) | (1U << 8) | 4U;
    b[55] = vaA; b[56] = 2048; b[57] = 0x01000001; b[58] = 0; b[59] = 2048; b[60] = (2U << 24) | (2U << 8) | 4U;
    b[85] = vaC; b[86] = 4096; b[87] = 0x01000001; b[88] = 0; b[89] = 4096;
    b[100] = 1; b[101] = (32U << 16) | 1U; b[102] = (32U << 16) | 1U; b[103] = 0x00010001; b[104] = 64; b[105] = 64;
    b[106] = 32; b[107] = (1U << 16) | 2U; b[108] = (1U << 16) | 2U; b[109] = 0x00010001; b[110] = 4096; b[111] = 128;
    b[112] = 1; b[113] = (32U << 16) | 2U; b[114] = (32U << 16) | 2U; b[115] = 0x00010001; b[116] = 128; b[117] = 128;
    b[118] = 0x00010001; b[119] = 0; b[120] = 0;
}

static void fill_int8_blob(uint32_t *b, uint32_t M, uint32_t N_blk, uint32_t vaB, uint32_t vaA, uint32_t vaC) {
    uint32_t b_bytes = 64 * N_blk * 64;
    uint32_t a_bytes = M * 64;
    uint32_t c_bytes = M * N_blk * 256;
    memset(b, 0, 4096);
    b[0] = (1U << 24) | (0x7U << 20) | (1U << 16) | (4U << 8) | 1U;
    b[1] = 1; b[2] = 0x0203;
    b[40] = vaB; b[41] = b_bytes; b[42] = 0x01000001; b[43] = 0; b[44] = b_bytes; b[45] = (2U << 24) | (1U << 8) | 4U;
    b[55] = vaA; b[56] = a_bytes; b[57] = 0x01000001; b[58] = 0; b[59] = a_bytes; b[60] = (2U << 24) | (2U << 8) | 4U;
    b[85] = vaC; b[86] = c_bytes; b[87] = 0x01000001; b[88] = 0; b[89] = c_bytes;
    b[100] = 1; b[101] = (M << 16) | 1U; b[102] = (M << 16) | 1U; b[103] = 0x00010001; b[104] = 64; b[105] = 64;
    b[106] = 64; b[107] = (1U << 16) | N_blk; b[108] = (1U << 16) | N_blk; b[109] = 0x00010001; b[110] = b_bytes; b[111] = N_blk * 64;
    b[112] = 1; b[113] = (M << 16) | N_blk; b[114] = (M << 16) | N_blk; b[115] = 0x00010001; b[116] = N_blk * 256; b[117] = N_blk * 256;
    b[118] = 0x00010001; b[119] = 0; b[120] = 0;
}

int main(void) {
    pci_set_cmd(0x0006);
    int fd = open("/sys/bus/pci/devices/0000:00:0a.0/resource0", O_RDWR | O_SYNC);
    if (fd < 0) return 1;
    volatile uint8_t *bar0 = mmap(NULL, 0x800000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (bar0 == MAP_FAILED) { close(fd); pci_set_cmd(0x0000); return 1; }

    uint32_t *pt1 = NULL, *pt2 = NULL;
    uint8_t *zpage = NULL;
    uint32_t *blob[4];
    uint8_t *tB[4], *tA[4], *tC[4];
    if (posix_memalign((void **)&pt1, 4096, 4096)) return 1;
    if (posix_memalign((void **)&pt2, 4096, 4096)) return 1;
    if (posix_memalign((void **)&zpage, 4096, 4096)) return 1;
    memset(pt1, 0, 4096); memset(pt2, 0, 4096); memset(zpage, 0, 4096);
    mlock(pt1, 4096); mlock(pt2, 4096); mlock(zpage, 4096);
    uint32_t zpfn = (uint32_t)(virt_to_phys(zpage) >> 12) | (7U << 29);

    uint32_t vaBlob[4] = { 0x00200000, 0x00204000, 0x00208000, 0x0020c000 };
    uint32_t vaB[4]    = { 0x00210000, 0x00240000, 0x00270000, 0x002a0000 };
    uint32_t vaA[4]    = { 0x00220000, 0x00250000, 0x00280000, 0x002b0000 };
    uint32_t vaC[4]    = { 0x00230000, 0x00260000, 0x00290000, 0x002c0000 };
    for (int c = 0; c < 4; c++) {
        if (posix_memalign((void **)&blob[c], 4096, 4096)) return 1;
        if (posix_memalign((void **)&tB[c],   4096, 16384)) return 1;
        if (posix_memalign((void **)&tA[c],   4096, 16384)) return 1;
        if (posix_memalign((void **)&tC[c],   4096, 32768)) return 1;
        memset(tB[c], 1, 16384); memset(tA[c], 1, 16384); memset(tC[c], 0, 32768);
        mlock(blob[c], 4096); mlock(tB[c], 16384); mlock(tA[c], 16384); mlock(tC[c], 32768);
        fill_fp16_blob(blob[c], vaB[c], vaA[c], vaC[c]);
        flush_range(blob[c], 4096);
        pt2[vaBlob[c] >> 12] = (uint32_t)(virt_to_phys(blob[c]) >> 12) | (7U << 29);
        for (int p = 0; p < 16; p++) {
            pt2[(vaB[c] >> 12) + p] = (p < 4) ? ((uint32_t)(virt_to_phys(tB[c] + p * 4096) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaA[c] >> 12) + p] = (p < 4) ? ((uint32_t)(virt_to_phys(tA[c] + p * 4096) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaC[c] >> 12) + p] = (p < 8) ? ((uint32_t)(virt_to_phys(tC[c] + p * 4096) >> 12) | (7U << 29)) : zpfn;
        }
    }
    uint64_t pt1_pa = virt_to_phys(pt1);
    pt1[0] = (uint32_t)(virt_to_phys(pt2) >> 12) | (1U << 28);
    flush_range(pt2, 4096); flush_range(pt1, 4096); flush_range(zpage, 4096);

    af_flr_reset();
    /* 1. Per-round micro-breakdown for 4x FP16 32x32x64 (16 rounds) */
    double t_flush_in = 0, t_pwr = 0, t_mmu = 0, t_hw = 0, t_flush_out = 0;
    const int ROUNDS = 16;
    for (int r = 0; r < ROUNDS; r++) {
        uint64_t t0 = now_ns();
        for (int c = 0; c < 4; c++) { flush_range(tA[c], 2048); flush_range(tB[c], 4096); flush_range(tC[c], 4096); }
        uint64_t t1 = now_ns();
        fast_power_cycle_4(bar0);
        uint64_t t2 = now_ns();
        volatile uint8_t *ice[4];
        uint32_t w0[4];
        for (int c = 0; c < 4; c++) {
            ice[c] = bar0 + ICE_OFF(c);
            init_ice_mmu(ice[c], pt1_pa);
            w0[c] = r32(ice[c], 0x106c);
            w32(ice[c], 0x9604, vaBlob[c]); w32(ice[c], 0x9608, 0); w32(ice[c], 0x9610, 0);
            w32(ice[c], 0x9474, vaBlob[c]); w32(ice[c], 0x9478, 0); w32(ice[c], 0x947c, 1);
            w32(ice[c], 0x9600, (128U << 16) | 2U);
            for (uint32_t o = 0x9484; o <= 0x9498; o += 4) w32(ice[c], o, 1);
        }
        uint64_t t3 = now_ns();
        for (int c = 0; c < 4; c++) w32(ice[c], 0x9408, 0x101);
        for (int c = 0; c < 4; c++) {
            w32(ice[c], 0x9400, crd_val(64, 0, 0, 1));
            w32(ice[c], 0x9400, crd_val(64, 1, 0, 1));
            w32(ice[c], 0x9400, crd_val(64, 3, 0, 0));
        }
        int d[4] = {0,0,0,0}, dc = 0;
        for (int i = 0; i < 100000 && dc < 4; i++) {
            for (int c = 0; c < 4; c++) if (!d[c] && (r32(ice[c], 0x106c) - w0[c]) >= 4096) { d[c] = 1; dc++; }
        }
        uint64_t t4 = now_ns();
        for (int c = 0; c < 4; c++) flush_range(tC[c], 4096);
        uint64_t t5 = now_ns();
        t_flush_in  += (double)(t1 - t0) / 1000.0;
        t_pwr       += (double)(t2 - t1) / 1000.0;
        t_mmu       += (double)(t3 - t2) / 1000.0;
        t_hw        += (double)(t4 - t3) / 1000.0;
        t_flush_out += (double)(t5 - t4) / 1000.0;
    }
    double tot = (t_flush_in + t_pwr + t_mmu + t_hw + t_flush_out) / ROUNDS;
    printf("FP16 4-ICE per-round breakdown (avg of %d rounds, total=%.1f us/round):\n", ROUNDS, tot);
    printf("  flush_in : %6.1f us (%4.1f%%)\n", t_flush_in / ROUNDS, 100.0 * t_flush_in / (tot * ROUNDS));
    printf("  pwr_cycle: %6.1f us (%4.1f%%)\n", t_pwr / ROUNDS, 100.0 * t_pwr / (tot * ROUNDS));
    printf("  mmu+regs : %6.1f us (%4.1f%%)\n", t_mmu / ROUNDS, 100.0 * t_mmu / (tot * ROUNDS));
    printf("  hw_run   : %6.1f us (%4.1f%%)\n", t_hw / ROUNDS, 100.0 * t_hw / (tot * ROUNDS));
    printf("  flush_out: %6.1f us (%4.1f%%)\n", t_flush_out / ROUNDS, 100.0 * t_flush_out / (tot * ROUNDS));

    /* 2. Compare single-step 0xf0 power cycle vs 4-step ramp */
    uint64_t tp0 = now_ns();
    for (int r = 0; r < ROUNDS; r++) fast_power_cycle_4_all(bar0);
    printf("single-step 0xf0 pwr_cycle avg: %.1f us (vs 4-step ramp %.1f us)\n",
           (double)(now_ns() - tp0) / (1000.0 * ROUNDS), t_pwr / ROUNDS);

    /* 3. Test larger exact INT8 single-pass tiles (M=32,64; N_blk=1,2) */
    uint32_t cfgs[4][2] = { {32, 1}, {64, 1}, {32, 2}, {64, 2} };
    for (int k = 0; k < 4; k++) {
        uint32_t M = cfgs[k][0], Nb = cfgs[k][1], N = Nb * 64;
        uint32_t c_bytes = M * N * 4;
        for (int c = 0; c < 4; c++) {
            memset(tB[c], 0, 16384); memset(tA[c], 0, 16384); memset(tC[c], 0, 32768);
            memset(tB[c], 1, 64 * N); memset(tA[c], 1, M * 64);
            fill_int8_blob(blob[c], M, Nb, vaB[c], vaA[c], vaC[c]);
            flush_range(blob[c], 4096); flush_range(tB[c], 16384); flush_range(tA[c], 16384); flush_range(tC[c], 32768);
        }
        fast_power_cycle_4(bar0);
        volatile uint8_t *ice[4];
        uint32_t w0[4];
        for (int c = 0; c < 4; c++) {
            ice[c] = bar0 + ICE_OFF(c);
            init_ice_mmu(ice[c], pt1_pa);
            w0[c] = r32(ice[c], 0x106c);
            w32(ice[c], 0x9604, vaBlob[c]); w32(ice[c], 0x9608, 0); w32(ice[c], 0x9610, 0);
            w32(ice[c], 0x9474, vaBlob[c]); w32(ice[c], 0x9478, 0); w32(ice[c], 0x947c, 1);
            w32(ice[c], 0x9600, (128U << 16) | 2U);
            for (uint32_t o = 0x9484; o <= 0x9498; o += 4) w32(ice[c], o, 1);
        }
        uint64_t t0 = now_ns();
        for (int c = 0; c < 4; c++) w32(ice[c], 0x9408, 0x101);
        for (int c = 0; c < 4; c++) {
            w32(ice[c], 0x9400, crd_val(1024, 0, 0, 1));
            w32(ice[c], 0x9400, crd_val(1024, 1, 0, 1));
            w32(ice[c], 0x9400, crd_val(1024, 3, 0, 0));
        }
        int d[4] = {0,0,0,0}, dc = 0;
        uint64_t td = t0;
        for (int i = 0; i < 300000 && dc < 4; i++) {
            for (int c = 0; c < 4; c++) if (!d[c] && (r32(ice[c], 0x106c) - w0[c]) >= c_bytes) { d[c] = 1; dc++; }
            if (dc == 4) { td = now_ns(); break; }
        }
        usleep(500);
        flush_range(tC[0], 32768);
        int32_t *ci = (int32_t *)tC[0];
        int exact = 0;
        for (uint32_t i = 0; i < M * N; i++) if (ci[i] == 64) exact++;
        double us = (double)(td - t0) / 1000.0;
        printf("INT8 4-ICE %2ux64x%3u (cB=%5u): d=%d/4 exact=%5d/%-5u hw=%5.1f us (%5.1f GOPS)\n",
               M, N, c_bytes, dc, exact, M * N, us, 4.0 * 2.0 * M * 64 * N / (us * 1000.0));
    }

    af_flr_reset();
    munmap((void *)bar0, 0x800000);
    close(fd);
    pci_set_cmd(0x0000);
    return 0;
}
