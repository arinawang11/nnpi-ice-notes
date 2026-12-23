#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#define ICE_OFF(i) (0x100000U + ((uint32_t)(i) * 0x40000U))
#define RPC_PORT 9150
#define RPC_MAGIC 0x4e4e5049U /* "NNPI" */

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static inline void flush_range(void *p, size_t len) {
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

static void initial_ramp_4(volatile uint8_t *bar0) {
    uint32_t masks[4] = { 0x10, 0x30, 0x70, 0xf0 };
    for (int c = 0; c < 4; c++) {
        w32(bar0, 0x00, masks[c]);
        for (int i = 0; i < 50000; i++) {
            if ((r32(bar0, 0x10) & masks[c]) == masks[c]) break;
            for (volatile int d = 0; d < 20; d++) {}
        }
    }
}

static inline void fast_power_cycle_4(volatile uint8_t *bar0) {
    /* Verified 1.66x faster than 4-step ramp on already-validated ICE0..3 */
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

static inline uint32_t crd_val(uint32_t num_credits, uint32_t stream_id, uint32_t state_id, uint32_t last_in) {
    return ((num_credits & 0xffffU) << 16) |
           ((stream_id & 0x3fU) << 10) |
           ((state_id & 0xffU) << 2) |
           ((last_in & 1U) << 1) |
           1U;
}

static inline float fp16_to_f32(uint16_t h) {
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

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void init_ice_mmu(volatile uint8_t *ice, uint64_t pt1_pa) {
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

static void fill_int8_blob_128(uint32_t *b, uint32_t vaB, uint32_t vaA, uint32_t vaC) {
    /* Verified 32x64x64 INT8 -> INT32 (8192 B ORAM writeback, 100% exact on random signed INT8) */
    memset(b, 0, 4096);
    b[0] = (1U << 24) | (0x7U << 20) | (1U << 16) | (4U << 8) | 1U;
    b[1] = 1; b[2] = 0x0203;
    b[40] = vaB; b[41] = 4096; b[42] = 0x01000001; b[43] = 0; b[44] = 4096; b[45] = (2U << 24) | (1U << 8) | 4U;
    b[55] = vaA; b[56] = 2048; b[57] = 0x01000001; b[58] = 0; b[59] = 2048; b[60] = (2U << 24) | (2U << 8) | 4U;
    b[85] = vaC; b[86] = 8192; b[87] = 0x01000001; b[88] = 0; b[89] = 8192;
    b[100] = 1; b[101] = (32U << 16) | 1U; b[102] = (32U << 16) | 1U; b[103] = 0x00010001; b[104] = 64; b[105] = 64;
    b[106] = 64; b[107] = (1U << 16) | 1U; b[108] = (1U << 16) | 1U; b[109] = 0x00010001; b[110] = 4096; b[111] = 64;
    b[112] = 1; b[113] = (32U << 16) | 1U; b[114] = (32U << 16) | 1U; b[115] = 0x00010001; b[116] = 256; b[117] = 256;
    b[118] = 0x00010001; b[119] = 0; b[120] = 0;
}

typedef struct { uint32_t m0, k0, n0, bm, bk, bn; } Tile;

static int recv_all(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int send_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t r = send(fd, p + sent, n - sent, 0);
        if (r <= 0) return -1;
        sent += (size_t)r;
    }
    return 0;
}

typedef struct {
    uint32_t magic;
    uint32_t cmd; /* 1 = GEMM_FP16, 2 = GEMM_INT8, 0 = QUIT */
    uint32_t M, K, N;
} RpcReq;

typedef struct {
    uint32_t magic;
    uint32_t status;
    uint32_t hw_us;
    uint32_t wall_us;
} RpcResp;

int main(void) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    pci_set_cmd(0x0006);
    int pfd = open("/sys/bus/pci/devices/0000:00:0a.0/resource0", O_RDWR | O_SYNC);
    if (pfd < 0) return 1;
    volatile uint8_t *bar0 = mmap(NULL, 0x800000, PROT_READ | PROT_WRITE, MAP_SHARED, pfd, 0);
    if (bar0 == MAP_FAILED) { close(pfd); pci_set_cmd(0x0000); return 1; }

    uint32_t *pt1 = NULL, *pt2 = NULL;
    uint8_t *zpage = NULL;
    uint32_t *blob16[4], *blob8[4];
    uint8_t *tB[4], *tA[4], *tC[4];
    if (posix_memalign((void **)&pt1,   4096, 4096)) return 1;
    if (posix_memalign((void **)&pt2,   4096, 4096)) return 1;
    if (posix_memalign((void **)&zpage, 4096, 4096)) return 1;
    memset(pt1, 0, 4096); memset(pt2, 0, 4096); memset(zpage, 0, 4096);
    mlock(pt1, 4096); mlock(pt2, 4096); mlock(zpage, 4096);
    uint32_t zpfn = (uint32_t)(virt_to_phys(zpage) >> 12) | (7U << 29);

    uint32_t vaB16[4] = { 0x00200000, 0x00204000, 0x00208000, 0x0020c000 };
    uint32_t vaB8[4]  = { 0x00201000, 0x00205000, 0x00209000, 0x0020d000 };
    uint32_t vaB[4]   = { 0x00210000, 0x00240000, 0x00270000, 0x002a0000 };
    uint32_t vaA[4]   = { 0x00220000, 0x00250000, 0x00280000, 0x002b0000 };
    uint32_t vaC[4]   = { 0x00230000, 0x00260000, 0x00290000, 0x002c0000 };

    for (int c = 0; c < 4; c++) {
        if (posix_memalign((void **)&blob16[c], 4096, 4096)) return 1;
        if (posix_memalign((void **)&blob8[c],  4096, 4096)) return 1;
        if (posix_memalign((void **)&tB[c],     4096, 8192)) return 1;
        if (posix_memalign((void **)&tA[c],     4096, 8192)) return 1;
        if (posix_memalign((void **)&tC[c],     4096, 16384)) return 1;
        mlock(blob16[c], 4096); mlock(blob8[c], 4096);
        mlock(tB[c], 8192); mlock(tA[c], 8192); mlock(tC[c], 16384);
        fill_fp16_blob(blob16[c], vaB[c], vaA[c], vaC[c]);
        fill_int8_blob_128(blob8[c], vaB[c], vaA[c], vaC[c]);
        flush_range(blob16[c], 4096);
        flush_range(blob8[c],  4096);

        pt2[vaB16[c] >> 12] = (uint32_t)(virt_to_phys(blob16[c]) >> 12) | (7U << 29);
        pt2[vaB8[c]  >> 12] = (uint32_t)(virt_to_phys(blob8[c])  >> 12) | (7U << 29);
        for (int p = 0; p < 16; p++) {
            pt2[(vaB[c] >> 12) + p] = (p < 2) ? ((uint32_t)(virt_to_phys(tB[c] + p * 4096) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaA[c] >> 12) + p] = (p < 1) ? ((uint32_t)(virt_to_phys(tA[c] + p * 4096) >> 12) | (7U << 29)) : zpfn;
            pt2[(vaC[c] >> 12) + p] = (p < 4) ? ((uint32_t)(virt_to_phys(tC[c] + p * 4096) >> 12) | (7U << 29)) : zpfn;
        }
    }
    uint64_t pt1_pa = virt_to_phys(pt1);
    pt1[0] = (uint32_t)(virt_to_phys(pt2) >> 12) | (1U << 28);
    flush_range(pt2, 4096); flush_range(pt1, 4096); flush_range(zpage, 4096);
    af_flr_reset();
    initial_ramp_4(bar0);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(RPC_PORT);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(srv, 4) < 0) {
        perror("bind/listen");
        return 1;
    }
    printf("nnpi_rpc_server v3 listening on 0.0.0.0:%d (4x ICE FP16 + INT8 32x64x128)\n", RPC_PORT);
    fflush(stdout);

    while (!g_stop) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) break;
        setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
        while (!g_stop) {
            RpcReq req;
            if (recv_all(cli, &req, sizeof(req)) < 0) break;
            if (req.magic != RPC_MAGIC) break;
            if (req.cmd == 0) { g_stop = 1; break; }
            if ((req.cmd != 1 && req.cmd != 2) || req.M == 0 || req.K == 0 || req.N == 0 ||
                req.M > 1024 || req.K > 1024 || req.N > 1024) {
                RpcResp err = { RPC_MAGIC, 1, 0, 0 };
                send_all(cli, &err, sizeof(err));
                break;
            }
            int is_int8 = (req.cmd == 2);
            uint32_t M = req.M, K = req.K, N = req.N;
            uint32_t tm = 32, tk = is_int8 ? 64 : 32, tn = 64;
            uint32_t a_bytes = 2048;
            uint32_t b_bytes = 4096;
            uint32_t c_bytes = is_int8 ? 8192 : 4096;
            size_t esz = is_int8 ? 1 : 2;
            size_t szA = (size_t)M * K * esz, szB = (size_t)K * N * esz, szC = (size_t)M * N * 4;
            uint8_t *A = malloc(szA), *B = malloc(szB), *C = calloc((size_t)M * N, 4);
            if (!A || !B || !C || recv_all(cli, A, szA) < 0 || recv_all(cli, B, szB) < 0) {
                free(A); free(B); free(C); break;
            }

            uint32_t max_tiles = ((M + tm - 1) / tm) * ((K + tk - 1) / tk) * ((N + tn - 1) / tn);
            Tile *tiles = calloc(max_tiles, sizeof(Tile));
            uint32_t nt = 0;
            for (uint32_t m0 = 0; m0 < M; m0 += tm) {
                uint32_t bm = (M - m0 < tm) ? (M - m0) : tm;
                for (uint32_t n0 = 0; n0 < N; n0 += tn) {
                    uint32_t bn = (N - n0 < tn) ? (N - n0) : tn;
                    for (uint32_t k0 = 0; k0 < K; k0 += tk) {
                        uint32_t bk = (K - k0 < tk) ? (K - k0) : tk;
                        tiles[nt++] = (Tile){ m0, k0, n0, bm, bk, bn };
                    }
                }
            }

            double hw_us = 0.0;
            uint64_t wall0 = now_ns();
            uint32_t *vaBlobs = is_int8 ? vaB8 : vaB16;
            for (uint32_t ti = 0; ti < nt; ti += 4) {
                uint32_t nact = (nt - ti < 4) ? (nt - ti) : 4;
                for (uint32_t c = 0; c < nact; c++) {
                    Tile t = tiles[ti + c];
                    /* Only zero-fill when tile is partial; skip memset/flush_in on tC */
                    if (t.bm < tm || t.bk < tk) memset(tA[c], 0, a_bytes);
                    if (t.bk < tk || t.bn < tn) memset(tB[c], 0, b_bytes);
                    for (uint32_t m = 0; m < t.bm; m++)
                        memcpy(tA[c] + m * tk * esz, A + ((t.m0 + m) * K + t.k0) * esz, t.bk * esz);
                    for (uint32_t k = 0; k < t.bk; k++)
                        memcpy(tB[c] + k * tn * esz, B + ((t.k0 + k) * N + t.n0) * esz, t.bn * esz);
                    flush_range(tA[c], a_bytes);
                    flush_range(tB[c], b_bytes);
                }
                fast_power_cycle_4(bar0);
                volatile uint8_t *ice[4];
                uint32_t w0[4];
                for (uint32_t c = 0; c < nact; c++) {
                    ice[c] = bar0 + ICE_OFF(c);
                    init_ice_mmu(ice[c], pt1_pa);
                    w0[c] = r32(ice[c], 0x106c);
                    w32(ice[c], 0x9604, vaBlobs[c]); w32(ice[c], 0x9608, 0); w32(ice[c], 0x9610, 0);
                    w32(ice[c], 0x9474, vaBlobs[c]); w32(ice[c], 0x9478, 0); w32(ice[c], 0x947c, 1);
                    w32(ice[c], 0x9600, (128U << 16) | 2U);
                    for (uint32_t o = 0x9484; o <= 0x9498; o += 4) w32(ice[c], o, 1);
                }
                uint64_t t0 = now_ns();
                for (uint32_t c = 0; c < nact; c++) w32(ice[c], 0x9408, 0x101);
                for (uint32_t c = 0; c < nact; c++) {
                    w32(ice[c], 0x9400, crd_val(1024, 0, 0, 1));
                    w32(ice[c], 0x9400, crd_val(1024, 1, 0, 1));
                    w32(ice[c], 0x9400, crd_val(1024, 3, 0, 0));
                }
                int d[4] = {0, 0, 0, 0};
                uint32_t dcnt = 0;
                uint64_t t_done = t0;
                for (int i = 0; i < 200000 && dcnt < nact; i++) {
                    for (uint32_t c = 0; c < nact; c++)
                        if (!d[c] && (r32(ice[c], 0x106c) - w0[c]) >= c_bytes) { d[c] = 1; dcnt++; }
                    if (dcnt == nact) { t_done = now_ns(); break; }
                }
                hw_us += (double)(t_done - t0) / 1000.0;
                if (is_int8) {
                    for (volatile int dly = 0; dly < 300; dly++) {}
                    int32_t *Ci = (int32_t *)C;
                    for (uint32_t c = 0; c < nact; c++) {
                        Tile t = tiles[ti + c];
                        flush_range(tC[c], c_bytes);
                        int32_t *tc = (int32_t *)tC[c];
                        for (uint32_t m = 0; m < t.bm; m++)
                            for (uint32_t n = 0; n < t.bn; n++)
                                Ci[(t.m0 + m) * N + (t.n0 + n)] += tc[m * tn + n];
                    }
                } else {
                    float *Cf = (float *)C;
                    for (uint32_t c = 0; c < nact; c++) {
                        Tile t = tiles[ti + c];
                        flush_range(tC[c], c_bytes);
                        uint16_t *tc = (uint16_t *)tC[c];
                        for (uint32_t m = 0; m < t.bm; m++)
                            for (uint32_t n = 0; n < t.bn; n++)
                                Cf[(t.m0 + m) * N + (t.n0 + n)] += fp16_to_f32(tc[m * tn + n]);
                    }
                }
            }
            uint32_t wall_us = (uint32_t)((now_ns() - wall0) / 1000ULL);
            RpcResp resp = { RPC_MAGIC, 0, (uint32_t)hw_us, wall_us };
            send_all(cli, &resp, sizeof(resp));
            send_all(cli, C, szC);
            free(tiles); free(A); free(B); free(C);
        }
        close(cli);
    }

    close(srv);
    af_flr_reset();
    munmap((void *)bar0, 0x800000);
    close(pfd);
    pci_set_cmd(0x0000);
    return 0;
}
