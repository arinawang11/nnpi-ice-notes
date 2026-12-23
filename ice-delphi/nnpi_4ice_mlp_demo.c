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
    b[106] = 32; b[107] = (1U << 16) | 2U; b[108] = (1U << 16) | 2U; b[109] = 0x00010001;
    b[110] = 4096; b[111] = 128;
    b[112] = 1; b[113] = (32U << 16) | 2U; b[114] = (32U << 16) | 2U; b[115] = 0x00010001;
    b[116] = 128; b[117] = 128;
    b[118] = 0x00010001; b[119] = 0; b[120] = 0;
}

typedef struct {
    volatile uint8_t *bar0;
    uint64_t pt1_pa;
    uint32_t *blob[4];
    uint16_t *tB[4], *tA[4], *tC[4];
} NnpiCtx;

typedef struct { uint32_t m0, k0, n0, bm, bk, bn; } Tile;

static void nnpi_gemm_fp16(NnpiCtx *ctx, const uint16_t *A, const uint16_t *B, float *C,
                           uint32_t M, uint32_t K, uint32_t N, double *hw_us_out, double *wall_ms_out) {
    uint32_t vaBlob[4] = { 0x00200000, 0x00204000, 0x00208000, 0x0020c000 };
    memset(C, 0, (size_t)M * N * sizeof(float));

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

    double hw_us = 0.0;
    uint64_t wall0 = now_ns();
    for (uint32_t ti = 0; ti < nt; ti += 4) {
        uint32_t nact = (nt - ti < 4) ? (nt - ti) : 4;
        for (uint32_t c = 0; c < nact; c++) {
            Tile t = tiles[ti + c];
            memset(ctx->tA[c], 0, 2048); memset(ctx->tB[c], 0, 4096); memset(ctx->tC[c], 0, 4096);
            for (uint32_t m = 0; m < t.bm; m++) memcpy(&ctx->tA[c][m * 32], &A[(t.m0 + m) * K + t.k0], t.bk * 2);
            for (uint32_t k = 0; k < t.bk; k++) memcpy(&ctx->tB[c][k * 64], &B[(t.k0 + k) * N + t.n0], t.bn * 2);
            flush_range(ctx->tA[c], 2048); flush_range(ctx->tB[c], 4096); flush_range(ctx->tC[c], 4096);
        }

        fast_power_cycle_4(ctx->bar0);
        volatile uint8_t *ice[4];
        uint32_t w0[4];
        for (uint32_t c = 0; c < nact; c++) {
            ice[c] = ctx->bar0 + ICE_OFF(c);
            init_ice_mmu(ice[c], ctx->pt1_pa);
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

        for (uint32_t c = 0; c < nact; c++) {
            Tile t = tiles[ti + c];
            flush_range(ctx->tC[c], 4096);
            for (uint32_t m = 0; m < t.bm; m++)
                for (uint32_t n = 0; n < t.bn; n++)
                    C[(t.m0 + m) * N + (t.n0 + n)] += fp16_to_f32(ctx->tC[c][m * 64 + n]);
        }
    }
    *hw_us_out = hw_us;
    *wall_ms_out = (double)(now_ns() - wall0) / 1e6;
    free(tiles);
}

static void cpu_linear_relu(const uint16_t *X, const uint16_t *W, const float *b, float *Y,
                            uint32_t M, uint32_t K, uint32_t N, int do_relu) {
    for (uint32_t m = 0; m < M; m++) {
        for (uint32_t n = 0; n < N; n++) {
            float acc = b[n];
            for (uint32_t k = 0; k < K; k++) acc += fp16_to_f32(X[m * K + k]) * fp16_to_f32(W[k * N + n]);
            Y[m * N + n] = (do_relu && acc < 0.0f) ? 0.0f : acc;
        }
    }
}

int main(void) {
    const uint32_t B = 32, D_IN = 128, D_HID = 128, D_OUT = 64;

    pci_set_cmd(0x0006);
    int fd = open("/sys/bus/pci/devices/0000:00:0a.0/resource0", O_RDWR | O_SYNC);
    if (fd < 0) return 1;
    volatile uint8_t *bar0 = mmap(NULL, 0x800000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (bar0 == MAP_FAILED) { close(fd); pci_set_cmd(0x0000); return 1; }

    NnpiCtx ctx;
    ctx.bar0 = bar0;
    uint32_t *pt1 = NULL, *pt2 = NULL;
    uint8_t *zpage = NULL;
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
        if (posix_memalign((void **)&ctx.blob[c], 4096, 4096)) return 1;
        if (posix_memalign((void **)&ctx.tB[c],   4096, 4096)) return 1;
        if (posix_memalign((void **)&ctx.tA[c],   4096, 4096)) return 1;
        if (posix_memalign((void **)&ctx.tC[c],   4096, 4096)) return 1;
        mlock(ctx.blob[c], 4096); mlock(ctx.tB[c], 4096); mlock(ctx.tA[c], 4096); mlock(ctx.tC[c], 4096);
        fill_fp16_blob(ctx.blob[c], vaB[c], vaA[c], vaC[c]);
        flush_range(ctx.blob[c], 4096);

        pt2[vaBlob[c] >> 12] = (uint32_t)(virt_to_phys(ctx.blob[c]) >> 12) | (7U << 29);
        for (int p = 0; p < 16; p++) {
            pt2[(vaB[c] >> 12) + p] = (p == 0) ? ((uint32_t)(virt_to_phys(ctx.tB[c]) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaA[c] >> 12) + p] = (p == 0) ? ((uint32_t)(virt_to_phys(ctx.tA[c]) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaC[c] >> 12) + p] = (p == 0) ? ((uint32_t)(virt_to_phys(ctx.tC[c]) >> 12) | (7U << 29)) : zpfn;
        }
    }
    ctx.pt1_pa = virt_to_phys(pt1);
    pt1[0] = (uint32_t)(virt_to_phys(pt2) >> 12) | (1U << 28);
    flush_range(pt2, 4096); flush_range(pt1, 4096); flush_range(zpage, 4096);

    /* Allocate deterministic 2-layer MLP weights and input batch */
    uint16_t *X = calloc(B * D_IN, sizeof(uint16_t));
    uint16_t *W1 = calloc(D_IN * D_HID, sizeof(uint16_t));
    uint16_t *W2 = calloc(D_HID * D_OUT, sizeof(uint16_t));
    float *b1 = calloc(D_HID, sizeof(float));
    float *b2 = calloc(D_OUT, sizeof(float));
    float *H_f = calloc(B * D_HID, sizeof(float));
    uint16_t *H_q = calloc(B * D_HID, sizeof(uint16_t));
    float *Y = calloc(B * D_OUT, sizeof(float));
    float *H_ref = calloc(B * D_HID, sizeof(float));
    uint16_t *H_ref_q = calloc(B * D_HID, sizeof(uint16_t));
    float *Y_ref = calloc(B * D_OUT, sizeof(float));

    uint32_t rng = 0x11500400U;
    for (uint32_t i = 0; i < B * D_IN; i++) { rng = rng * 1664525U + 1013904223U; X[i] = f32_to_fp16((float)((int)((rng >> 24) % 5) - 2)); }
    for (uint32_t i = 0; i < D_IN * D_HID; i++) { rng = rng * 1664525U + 1013904223U; W1[i] = f32_to_fp16((float)((int)((rng >> 24) % 5) - 2)); }
    for (uint32_t i = 0; i < D_HID * D_OUT; i++) { rng = rng * 1664525U + 1013904223U; W2[i] = f32_to_fp16((float)((int)((rng >> 24) % 5) - 2)); }
    for (uint32_t i = 0; i < D_HID; i++) b1[i] = (float)((int)(i % 3) - 1);
    for (uint32_t i = 0; i < D_OUT; i++) b2[i] = (float)((int)(i % 5) - 2);

    af_flr_reset();
    double hw1 = 0, w1 = 0, hw2 = 0, w2 = 0;
    uint64_t t_all0 = now_ns();
    nnpi_gemm_fp16(&ctx, X, W1, H_f, B, D_IN, D_HID, &hw1, &w1);
    for (uint32_t m = 0; m < B; m++) {
        for (uint32_t n = 0; n < D_HID; n++) {
            float v = H_f[m * D_HID + n] + b1[n];
            H_q[m * D_HID + n] = f32_to_fp16(v > 0.0f ? v : 0.0f);
        }
    }
    nnpi_gemm_fp16(&ctx, H_q, W2, Y, B, D_HID, D_OUT, &hw2, &w2);
    for (uint32_t m = 0; m < B; m++)
        for (uint32_t n = 0; n < D_OUT; n++)
            Y[m * D_OUT + n] += b2[n];
    double total_ms = (double)(now_ns() - t_all0) / 1e6;

    /* CPU reference */
    cpu_linear_relu(X, W1, b1, H_ref, B, D_IN, D_HID, 1);
    for (uint32_t i = 0; i < B * D_HID; i++) H_ref_q[i] = f32_to_fp16(H_ref[i]);
    cpu_linear_relu(H_ref_q, W2, b2, Y_ref, B, D_HID, D_OUT, 0);

    uint32_t exact = 0;
    float max_err = 0.0f;
    for (uint32_t i = 0; i < B * D_OUT; i++) {
        float err = fabsf(Y[i] - Y_ref[i]);
        if (err == 0.0f) exact++;
        if (err > max_err) max_err = err;
    }

    double flops = 2.0 * B * D_IN * D_HID + 2.0 * B * D_HID * D_OUT;
    printf("2-Layer MLP (B=%u, %u->%u->%u, ReLU) on 4x ICE (ICE0..3):\n", B, D_IN, D_HID, D_OUT);
    printf("  Layer 1 (FC+ReLU): hw=%5.1f us  wall=%4.2f ms\n", hw1, w1);
    printf("  Layer 2 (FC):      hw=%5.1f us  wall=%4.2f ms\n", hw2, w2);
    printf("  Total:             hw=%5.1f us (%.2f GFLOPS)  wall=%4.2f ms (%.2f GFLOPS, %.0f samples/s)\n",
           hw1 + hw2, flops / ((hw1 + hw2) * 1000.0), total_ms, flops / (total_ms * 1e6), B * 1000.0 / total_ms);
    printf("  Verify vs CPU FP32: exact=%u/%u  max_err=%.4f\n", exact, B * D_OUT, max_err);
    printf("  Sample logits[0..4]: %.1f %.1f %.1f %.1f %.1f\n", Y[0], Y[1], Y[2], Y[3], Y[4]);

    af_flr_reset();
    munmap((void *)bar0, 0x800000);
    close(fd);
    pci_set_cmd(0x0000);
    return 0;
}
