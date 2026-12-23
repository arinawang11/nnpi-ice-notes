#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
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

static uint32_t crd_val(uint32_t num_credits, uint32_t stream_id, uint32_t state_id, uint32_t last_in) {
    return ((num_credits & 0xffffU) << 16) |
           ((stream_id & 0x3fU) << 10) |
           ((state_id & 0xffU) << 2) |
           ((last_in & 1U) << 1) |
           1U;
}

static float fp16_to_f32(uint16_t h) {
    uint32_t s = (h >> 15) & 1U;
    uint32_t e = (h >> 10) & 0x1fU;
    uint32_t m = h & 0x3ffU;
    uint32_t f;
    if (e == 0) {
        if (m == 0) return s ? -0.0f : 0.0f;
        while (!(m & 0x400U)) { m <<= 1; e--; }
        e++; m &= ~0x400U;
    } else if (e == 31) {
        f = (s << 31) | 0x7f800000U | (m << 13);
        float out; memcpy(&out, &f, 4); return out;
    }
    f = (s << 31) | ((e + 112U) << 23) | (m << 13);
    float out; memcpy(&out, &f, 4); return out;
}

static uint16_t f32_to_fp16(float x) {
    uint32_t f; memcpy(&f, &x, 4);
    uint32_t s = (f >> 16) & 0x8000U;
    int32_t e = (int32_t)((f >> 23) & 0xffU) - 127 + 15;
    uint32_t m = f & 0x7fffffU;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7c00U);
    return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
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
    b[100] = 1; b[101] = (32U << 16) | 1U; b[102] = (32U << 16) | 1U; b[103] = 0x00010001;
    b[104] = 64; b[105] = 64;
    b[106] = 32; b[107] = (1U << 16) | 2U; b[108] = (1U << 16) | 2U; b[109] = 0x00010001; b[110] = 4096; b[111] = 128;
    b[112] = 1; b[113] = (32U << 16) | 2U; b[114] = (32U << 16) | 2U; b[115] = 0x00010001; b[116] = 128; b[117] = 128;
    b[118] = 0x00010001; b[119] = 0; b[120] = 0;
}

typedef struct { uint32_t m0, k0, n0, bm, bk, bn; } Tile;

static void bench_gemm_4ice(volatile uint8_t *bar0, uint64_t pt1_pa,
                            uint32_t *blob[4], uint16_t *tB[4], uint16_t *tA[4], uint16_t *tC[4],
                            uint32_t M, uint32_t K, uint32_t N, int verify) {
    uint32_t vaBlob[4] = { 0x00200000, 0x00204000, 0x00208000, 0x0020c000 };
    uint32_t vaB[4]    = { 0x00210000, 0x00240000, 0x00270000, 0x002a0000 };
    uint32_t vaA[4]    = { 0x00220000, 0x00250000, 0x00280000, 0x002b0000 };
    uint32_t vaC[4]    = { 0x00230000, 0x00260000, 0x00290000, 0x002c0000 };

    uint16_t *A = calloc((size_t)M * K, sizeof(uint16_t));
    uint16_t *B = calloc((size_t)K * N, sizeof(uint16_t));
    float *C    = calloc((size_t)M * N, sizeof(float));
    uint32_t rng = 0x20261223U ^ (M * 31 + K * 17 + N);
    for (size_t i = 0; i < (size_t)M * K; i++) { rng = rng * 1664525U + 1013904223U; A[i] = f32_to_fp16((float)((int)((rng >> 24) % 5) - 2)); }
    for (size_t i = 0; i < (size_t)K * N; i++) { rng = rng * 1664525U + 1013904223U; B[i] = f32_to_fp16((float)((int)((rng >> 24) % 5) - 2)); }

    uint32_t max_tiles = ((M + 31) / 32) * ((K + 31) / 32) * ((N + 63) / 64);
    Tile *tiles = calloc(max_tiles, sizeof(Tile));
    uint32_t nt = 0;
    for (uint32_t m0 = 0; m0 < M; m0 += 32) {
        uint32_t bm = (M - m0 < 32) ? (M - m0) : 32;
        for (uint32_t n0 = 0; n0 < N; n0 += 64) {
            uint32_t bn = (N - n0 < 64) ? (N - n0) : 64;
            for (uint32_t k0 = 0; k0 < K; k0 += 32) {
                uint32_t bk = (K - k0 < 32) ? (K - k0) : 32;
                tiles[nt++] = (Tile){ m0, k0, n0, bm, bk, bn };
            }
        }
    }

    for (int c = 0; c < 4; c++) {
        fill_fp16_blob(blob[c], vaB[c], vaA[c], vaC[c]);
        flush_range(blob[c], 4096);
    }

    double hw_us = 0.0;
    uint32_t done_rounds = 0;
    uint64_t wall0 = now_ns();
    for (uint32_t ti = 0; ti < nt; ti += 4) {
        uint32_t nact = (nt - ti < 4) ? (nt - ti) : 4;
        for (uint32_t c = 0; c < nact; c++) {
            Tile t = tiles[ti + c];
            memset(tA[c], 0, 2048); memset(tB[c], 0, 4096); memset(tC[c], 0, 4096);
            for (uint32_t m = 0; m < t.bm; m++) memcpy(&tA[c][m * 32], &A[(t.m0 + m) * K + t.k0], t.bk * 2);
            for (uint32_t k = 0; k < t.bk; k++) memcpy(&tB[c][k * 64], &B[(t.k0 + k) * N + t.n0], t.bn * 2);
            flush_range(tA[c], 2048); flush_range(tB[c], 4096); flush_range(tC[c], 4096);
        }

        fast_power_cycle_4(bar0);
        volatile uint8_t *ice[4];
        uint32_t w0[4];
        for (uint32_t c = 0; c < nact; c++) {
            ice[c] = bar0 + ICE_OFF(c);
            init_ice_mmu(ice[c], pt1_pa);
            w0[c] = r32(ice[c], 0x106c);
            w32(ice[c], 0x9604, vaBlob[c]); w32(ice[c], 0x9608, 0); w32(ice[c], 0x9610, 0);
            w32(ice[c], 0x9474, vaBlob[c]); w32(ice[c], 0x9478, 0); w32(ice[c], 0x947c, 1);
            w32(ice[c], 0x9600, (128U << 16) | 2U);
            for (uint32_t o = 0x9484; o <= 0x9498; o += 4) w32(ice[c], o, 1);
        }
        uint64_t t0 = now_ns();
        for (uint32_t c = 0; c < nact; c++) w32(ice[c], 0x9408, 0x101);
        for (uint32_t c = 0; c < nact; c++) {
            w32(ice[c], 0x9400, crd_val(64, 0, 0, 1));
            w32(ice[c], 0x9400, crd_val(64, 1, 0, 1));
            w32(ice[c], 0x9400, crd_val(64, 3, 0, 0));
        }
        int d[4] = {0, 0, 0, 0};
        uint32_t dcnt = 0;
        uint64_t t_done = t0;
        for (int i = 0; i < 100000 && dcnt < nact; i++) {
            for (uint32_t c = 0; c < nact; c++) {
                if (!d[c] && (r32(ice[c], 0x106c) - w0[c]) >= 4096) { d[c] = 1; dcnt++; }
            }
            if (dcnt == nact) { t_done = now_ns(); break; }
        }
        hw_us += (double)(t_done - t0) / 1000.0;
        if (dcnt == nact) done_rounds++;

        for (uint32_t c = 0; c < nact; c++) {
            Tile t = tiles[ti + c];
            flush_range(tC[c], 4096);
            for (uint32_t m = 0; m < t.bm; m++)
                for (uint32_t n = 0; n < t.bn; n++)
                    C[(t.m0 + m) * N + (t.n0 + n)] += fp16_to_f32(tC[c][m * 64 + n]);
        }
    }
    double wall_ms = (double)(now_ns() - wall0) / 1e6;
    double flops = 2.0 * M * K * N;
    double hw_gf = flops / (hw_us * 1000.0);
    double wall_gf = flops / (wall_ms * 1e6);

    if (verify) {
        uint32_t exact = 0;
        float max_err = 0.0f;
        for (uint32_t m = 0; m < M; m++) {
            for (uint32_t n = 0; n < N; n++) {
                float acc = 0.0f;
                for (uint32_t k = 0; k < K; k++) acc += fp16_to_f32(A[m * K + k]) * fp16_to_f32(B[k * N + n]);
                float err = fabsf(C[m * N + n] - acc);
                if (err == 0.0f) exact++;
                if (err > max_err) max_err = err;
            }
        }
        printf("4-ICE FP16 %3ux%3ux%3u (%3u tiles, ok=%u): exact=%u/%u err=%.4f  hw=%6.1f us (%5.2f GFLOPS)  wall=%5.2f ms (%5.2f GFLOPS)\n",
               M, K, N, nt, done_rounds, exact, M * N, max_err, hw_us, hw_gf, wall_ms, wall_gf);
    } else {
        printf("4-ICE FP16 %3ux%3ux%3u (%3u tiles, ok=%u): hw=%6.1f us (%5.2f GFLOPS)  wall=%5.2f ms (%5.2f GFLOPS)\n",
               M, K, N, nt, done_rounds, hw_us, hw_gf, wall_ms, wall_gf);
    }
    fflush(stdout);
    free(A); free(B); free(C); free(tiles);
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
    uint16_t *tB[4], *tA[4], *tC[4];
    if (posix_memalign((void **)&pt1,   4096, 4096)) return 1;
    if (posix_memalign((void **)&pt2,   4096, 4096)) return 1;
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
        if (posix_memalign((void **)&tB[c],   4096, 4096)) return 1;
        if (posix_memalign((void **)&tA[c],   4096, 4096)) return 1;
        if (posix_memalign((void **)&tC[c],   4096, 4096)) return 1;
        memset(tB[c], 0, 4096); memset(tA[c], 0, 4096); memset(tC[c], 0, 4096);
        mlock(blob[c], 4096); mlock(tB[c], 4096); mlock(tA[c], 4096); mlock(tC[c], 4096);

        pt2[vaBlob[c] >> 12] = (uint32_t)(virt_to_phys(blob[c]) >> 12) | (7U << 29);
        for (int p = 0; p < 16; p++) {
            pt2[(vaB[c] >> 12) + p] = (p == 0) ? ((uint32_t)(virt_to_phys(tB[c]) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaA[c] >> 12) + p] = (p == 0) ? ((uint32_t)(virt_to_phys(tA[c]) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaC[c] >> 12) + p] = (p == 0) ? ((uint32_t)(virt_to_phys(tC[c]) >> 12) | (7U << 29)) : zpfn;
        }
    }
    uint64_t pt1_pa = virt_to_phys(pt1);
    pt1[0] = (uint32_t)(virt_to_phys(pt2) >> 12) | (1U << 28);
    flush_range(pt2, 4096); flush_range(pt1, 4096); flush_range(zpage, 4096);

    af_flr_reset();
    bench_gemm_4ice(bar0, pt1_pa, blob, tB, tA, tC, 128, 128, 128, 1);
    bench_gemm_4ice(bar0, pt1_pa, blob, tB, tA, tC, 256, 128, 128, 0);
    bench_gemm_4ice(bar0, pt1_pa, blob, tB, tA, tC, 512, 128, 128, 0);

    af_flr_reset();
    munmap((void *)bar0, 0x800000);
    close(fd);
    pci_set_cmd(0x0000);
    return 0;
}
