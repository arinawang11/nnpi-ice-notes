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

static void power_on_4(volatile uint8_t *bar0) {
    uint32_t masks[4] = { 0x10, 0x30, 0x70, 0xf0 };
    for (int c = 0; c < 4; c++) {
        w32(bar0, 0x00, masks[c]);
        for (int i = 0; i < 500; i++) {
            if ((r32(bar0, 0x10) & masks[c]) == masks[c]) break;
            usleep(100);
        }
    }
}

static void setup_blob_int8(uint32_t *b, uint32_t M, uint32_t K, uint32_t N_blk,
                            uint32_t vaB, uint32_t vaA, uint32_t vaC) {
    uint32_t b_bytes = K * N_blk * 64;
    uint32_t a_bytes = M * K;
    uint32_t c_bytes = M * N_blk * 256;
    memset(b, 0, 4096);
    /* data_type=1 (INT8 DFP), bypass_quant=1, op_type=7 (signed), algo=4 (GEMM), start=1 */
    b[0] = (1U << 24) | (0x7U << 20) | (1U << 16) | (4U << 8) | 1U;
    b[1] = 1; b[2] = 0x0203;
    b[40] = vaB; b[41] = b_bytes; b[42] = 0x01000001; b[43] = 0; b[44] = b_bytes; b[45] = (2U << 24) | (1U << 8) | 4U;
    b[55] = vaA; b[56] = a_bytes; b[57] = 0x01000001; b[58] = 0; b[59] = a_bytes; b[60] = (2U << 24) | (2U << 8) | 4U;
    b[85] = vaC; b[86] = c_bytes; b[87] = 0x01000001; b[88] = 0; b[89] = c_bytes;

    uint32_t k_blk = K / 64;
    b[100] = 1; b[101] = (M << 16) | k_blk; b[102] = (M << 16) | k_blk; b[103] = 0x00010001;
    b[104] = k_blk * 64; b[105] = k_blk * 64;
    b[106] = 64; b[107] = (k_blk << 16) | N_blk; b[108] = (k_blk << 16) | N_blk; b[109] = 0x00010001;
    b[110] = N_blk * 64 * 32; b[111] = N_blk * 64;
    b[112] = 1; b[113] = (M << 16) | N_blk; b[114] = (M << 16) | N_blk; b[115] = 0x00010001;
    b[116] = N_blk * 256; b[117] = N_blk * 256;
    b[118] = 0x00010001; b[119] = 0; b[120] = 0;
}

static void setup_blob_fp16(uint32_t *b, uint32_t M, uint32_t K, uint32_t N_blk,
                            uint32_t vaB, uint32_t vaA, uint32_t vaC) {
    uint32_t b_bytes = K * N_blk * 64;
    uint32_t a_bytes = M * K * 2;
    uint32_t c_bytes = M * N_blk * 64;
    memset(b, 0, 4096);
    b[0] = (1U << 24) | (0x7U << 20) | (0U << 16) | (4U << 8) | 1U;
    b[1] = 1; b[2] = 0x0203;
    b[40] = vaB; b[41] = b_bytes; b[42] = 0x01000001; b[43] = 0; b[44] = b_bytes; b[45] = (2U << 24) | (1U << 8) | 4U;
    b[55] = vaA; b[56] = a_bytes; b[57] = 0x01000001; b[58] = 0; b[59] = a_bytes; b[60] = (2U << 24) | (2U << 8) | 4U;
    b[85] = vaC; b[86] = c_bytes; b[87] = 0x01000001; b[88] = 0; b[89] = c_bytes;

    uint32_t k_blk = K / 32;
    b[100] = 1; b[101] = (M << 16) | k_blk; b[102] = (M << 16) | k_blk; b[103] = 0x00010001;
    b[104] = k_blk * 64; b[105] = k_blk * 64;
    b[106] = 32; b[107] = (k_blk << 16) | N_blk; b[108] = (k_blk << 16) | N_blk; b[109] = 0x00010001;
    b[110] = N_blk * 64 * 32; b[111] = N_blk * 64;
    b[112] = 1; b[113] = (M << 16) | N_blk; b[114] = (M << 16) | N_blk; b[115] = 0x00010001;
    b[116] = N_blk * 64; b[117] = N_blk * 64;
    b[118] = 0x00010001; b[119] = 0; b[120] = 0;
}

static void run_bench(volatile uint8_t *bar0, uint64_t pt1_pa,
                      uint8_t *blob[4], uint8_t *matB, uint8_t *matA[4], uint8_t *matC[4],
                      const char *label, int is_int8, uint32_t M, uint32_t K, uint32_t N_blk) {
    uint32_t vaBlob[4] = { 0x00200000, 0x00204000, 0x00208000, 0x0020c000 };
    uint32_t vaA[4]    = { 0x00220000, 0x00240000, 0x00260000, 0x00280000 };
    uint32_t vaC[4]    = { 0x00230000, 0x00250000, 0x00270000, 0x00290000 };
    uint32_t N = N_blk * (is_int8 ? 64 : 32);
    uint32_t c_bytes = M * N * (is_int8 ? 4 : 2);

    for (int c = 0; c < 4; c++) {
        memset(matC[c], 0, 16384);
        if (is_int8) setup_blob_int8((uint32_t *)blob[c], M, K, N_blk, 0x00210000, vaA[c], vaC[c]);
        else         setup_blob_fp16((uint32_t *)blob[c], M, K, N_blk, 0x00210000, vaA[c], vaC[c]);
        flush_range(blob[c], 4096);
        flush_range(matC[c], 16384);
    }

    af_flr_reset();
    power_on_4(bar0);

    volatile uint8_t *ice[4];
    uint32_t w0[4], r0[4];
    for (int c = 0; c < 4; c++) {
        ice[c] = bar0 + ICE_OFF(c);
        init_ice_mmu(ice[c], pt1_pa);
        r0[c] = r32(ice[c], 0x1068);
        w0[c] = r32(ice[c], 0x106c);
        w32(ice[c], 0x9604, vaBlob[c]); w32(ice[c], 0x9608, 0); w32(ice[c], 0x9610, 0);
        w32(ice[c], 0x9474, vaBlob[c]); w32(ice[c], 0x9478, 0); w32(ice[c], 0x947c, 1);
        w32(ice[c], 0x9600, (128U << 16) | 2U);
        for (uint32_t o = 0x9484; o <= 0x9498; o += 4) w32(ice[c], o, 1);
    }

    uint64_t t0 = now_ns();
    for (int c = 0; c < 4; c++) w32(ice[c], 0x9408, 0x101);
    for (int c = 0; c < 4; c++) {
        w32(ice[c], 0x9400, crd_val(256, 0, 0, 1));
        w32(ice[c], 0x9400, crd_val(256, 1, 0, 1));
        w32(ice[c], 0x9400, crd_val(256, 3, 0, 0));
    }
    int d[4] = {0, 0, 0, 0}, dcnt = 0;
    uint64_t t_done = t0;
    for (int i = 0; i < 200000 && dcnt < 4; i++) {
        for (int c = 0; c < 4; c++) {
            if (!d[c] && (r32(ice[c], 0x106c) - w0[c]) >= c_bytes) { d[c] = 1; dcnt++; }
        }
        if (dcnt == 4) { t_done = now_ns(); break; }
    }
    double us = (double)(t_done - t0) / 1000.0;
    double ops = 4.0 * (2.0 * M * K * N);
    double gops = (dcnt == 4 && us > 0.0) ? (ops / (us * 1000.0)) : 0.0;
    uint32_t dw0 = r32(ice[0], 0x106c) - w0[0];
    uint32_t dr0 = r32(ice[0], 0x1068) - r0[0];
    uint32_t f0  = r32(ice[0], 0x1040);
    printf("%-16s 4-ICE %3ux%3ux%3u: done=%d/4 dR0=%-6u dW0=%-5u F0=%08x time=%6.1f us (%6.2f %s)\n",
           label, M, K, N, dcnt, dr0, dw0, f0, us, gops, is_int8 ? "GOPS" : "GFLOPS");
    fflush(stdout);

    w32(bar0, 0x00, 0x10);
    usleep(500);
}

int main(void) {
    pci_set_cmd(0x0006);
    int fd = open("/sys/bus/pci/devices/0000:00:0a.0/resource0", O_RDWR | O_SYNC);
    if (fd < 0) return 1;
    volatile uint8_t *bar0 = mmap(NULL, 0x800000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (bar0 == MAP_FAILED) { close(fd); pci_set_cmd(0x0000); return 1; }

    uint32_t *pt1 = NULL, *pt2 = NULL;
    uint8_t *zpage = NULL, *matB = NULL;
    uint8_t *blob[4], *matA[4], *matC[4];
    if (posix_memalign((void **)&pt1,   4096, 4096)) return 1;
    if (posix_memalign((void **)&pt2,   4096, 4096)) return 1;
    if (posix_memalign((void **)&zpage, 4096, 4096)) return 1;
    if (posix_memalign((void **)&matB,  4096, 65536)) return 1;
    memset(pt1, 0, 4096); memset(pt2, 0, 4096); memset(zpage, 0, 4096); memset(matB, 1, 65536);
    mlock(pt1, 4096); mlock(pt2, 4096); mlock(zpage, 4096); mlock(matB, 65536);
    uint32_t zpfn = (uint32_t)(virt_to_phys(zpage) >> 12) | (7U << 29);

    for (int c = 0; c < 4; c++) {
        if (posix_memalign((void **)&blob[c], 4096, 4096)) return 1;
        if (posix_memalign((void **)&matA[c], 4096, 32768)) return 1;
        if (posix_memalign((void **)&matC[c], 4096, 32768)) return 1;
        memset(matA[c], 1, 32768); memset(matC[c], 0, 32768);
        mlock(blob[c], 4096); mlock(matA[c], 32768); mlock(matC[c], 32768);
    }

    uint32_t vaBlob[4] = { 0x00200000, 0x00204000, 0x00208000, 0x0020c000 };
    uint32_t vaA[4]    = { 0x00220000, 0x00240000, 0x00260000, 0x00280000 };
    uint32_t vaC[4]    = { 0x00230000, 0x00250000, 0x00270000, 0x00290000 };

    uint64_t pt1_pa = virt_to_phys(pt1);
    for (int p = 0; p < 16; p++) {
        pt2[0x210 + p] = (uint32_t)(virt_to_phys(matB + p * 4096) >> 12) | (7U << 29);
    }
    for (int c = 0; c < 4; c++) {
        pt2[vaBlob[c] >> 12] = (uint32_t)(virt_to_phys(blob[c]) >> 12) | (7U << 29);
        for (int p = 0; p < 16; p++) {
            pt2[(vaA[c] >> 12) + p] = (p < 8) ? ((uint32_t)(virt_to_phys(matA[c] + p * 4096) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaC[c] >> 12) + p] = (p < 8) ? ((uint32_t)(virt_to_phys(matC[c] + p * 4096) >> 12) | (7U << 29)) : zpfn;
        }
        flush_range(matA[c], 32768);
    }
    pt1[0] = (uint32_t)(virt_to_phys(pt2) >> 12) | (1U << 28);
    flush_range(pt2, 4096); flush_range(pt1, 4096); flush_range(zpage, 4096); flush_range(matB, 65536);

    run_bench(bar0, pt1_pa, blob, matB, matA, matC, "FP16_base",  0, 32, 32,  2);
    run_bench(bar0, pt1_pa, blob, matB, matA, matC, "FP16_k64",   0, 32, 64,  2);
    run_bench(bar0, pt1_pa, blob, matB, matA, matC, "FP16_k128",  0, 32, 128, 2);
    run_bench(bar0, pt1_pa, blob, matB, matA, matC, "FP16_k256",  0, 32, 256, 2);
    run_bench(bar0, pt1_pa, blob, matB, matA, matC, "INT8_base",  1, 16, 64,  1);
    run_bench(bar0, pt1_pa, blob, matB, matA, matC, "INT8_k128",  1, 16, 128, 1);
    run_bench(bar0, pt1_pa, blob, matB, matA, matC, "INT8_k256",  1, 16, 256, 1);

    af_flr_reset();
    munmap((void *)bar0, 0x800000);
    close(fd);
    pci_set_cmd(0x0000);
    return 0;
}