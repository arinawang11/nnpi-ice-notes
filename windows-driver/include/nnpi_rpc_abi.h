/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NNPI_RPC_ABI_H
#define NNPI_RPC_ABI_H

#include <stdint.h>
#include <stddef.h>

/* Dual-plane PCIe DMA GEMM RPC ABI.
 *
 * Control / management plane (SSH, SCP, logs, NBD) stays on the existing
 * NNPI_NET_* / TAP bridge untouched. This ABI defines a separate compute
 * data plane intended to ride a dedicated non-context IPC channel carrying
 * CHAN_GENERIC_MSG_PACKET (opcode 33, service "nnpi_gemm_rpc" on card-side
 * /dev/sphcs_genmsg) or a dedicated DMA shared-memory ring buffer.
 */

#define NNPI_RPC_ABI_VERSION     1U
#define NNPI_RPC_MAGIC           0x4e4e5049U /* "NNPI" little-endian */
#define NNPI_RPC_SERVICE_NAME    "nnpi_gemm_rpc"

/* Next unused buffered IOCTLs after NNPI_HOSTWIN_WRITE_IOCTL (0x821). */
#define NNPI_RPC_SUBMIT_IOCTL    0x8000e088U /* function 0x822, BUFFERED, READ|WRITE */
#define NNPI_RPC_QUERY_IOCTL     0x8000608cU /* function 0x823, BUFFERED, READ */

/* Wire opcodes carried inside a RPC frame header. */
#define NNPI_RPC_CMD_QUIT        0U
#define NNPI_RPC_CMD_GEMM_FP16   1U /* A,B: fp16; C: fp32 (32x32x64 tiles) */
#define NNPI_RPC_CMD_GEMM_INT8   2U /* A,B: int8; C: int32 (32x64x64 tiles) */
#define NNPI_RPC_CMD_PING        3U /* health/latency echo */

/* Bounds chosen to keep common-buffer DMA allocations predictable. */
#define NNPI_RPC_MAX_DIM         1024U
#define NNPI_RPC_MAX_TENSOR_BYTES (4U * 1024U * 1024U) /* 4 MiB per matrix */
#define NNPI_RPC_FRAME_MAX_BYTES 4096U /* sphcs_genmsg packet size field is 12 bits */
#define NNPI_RPC_GENMSG_OPCODE   33U   /* NNP_IPC_H2C/C2H_OP_CHAN_GENERIC_MSG_PACKET */

/* Status / failure codes. */
#define NNPI_RPC_OK              0U
#define NNPI_RPC_ERR_INVALID     1U
#define NNPI_RPC_ERR_IDENTITY    2U
#define NNPI_RPC_ERR_BUSY        3U
#define NNPI_RPC_ERR_NOT_READY   4U
#define NNPI_RPC_ERR_DMA         5U
#define NNPI_RPC_ERR_TIMEOUT     6U
#define NNPI_RPC_ERR_OVERFLOW    7U
#define NNPI_RPC_ERR_CLOSING     8U

/* Fixed 32-byte wire frame header shared between host driver and card daemon. */
struct nnpi_rpc_wire_hdr {
    uint32_t magic;       /* NNPI_RPC_MAGIC */
    uint32_t version;     /* NNPI_RPC_ABI_VERSION */
    uint32_t cmd;         /* NNPI_RPC_CMD_* */
    uint32_t seq;         /* caller sequence number */
    uint32_t m, k, n;     /* GEMM shape (0 for PING/QUIT) */
    uint32_t payload_len; /* bytes following this header (0 for response errors) */
};

/* Fixed 64-byte IOCTL submit request header (no user DMA/physical pointers). */
struct nnpi_rpc_request {
    uint32_t version, size;
    uint64_t generation, epoch;
    uint32_t cmd, seq;
    uint32_t m, k, n;
    uint32_t a_bytes, b_bytes, c_bytes;
    uint32_t flags;
    uint32_t reserved;
};

/* Fixed 64-byte IOCTL / completion response header. */
struct nnpi_rpc_response {
    uint32_t version, size;
    uint64_t generation, epoch;
    uint32_t status, phase;
    uint32_t seq, hw_us;
    uint32_t card_wall_us, host_wall_us;
    uint32_t bytes_in, bytes_out;
    uint32_t active_cores, closing;
};

/* Shared-memory DMA ring descriptor (32 bytes, cacheline-friendly pair). */
struct nnpi_rpc_ring_desc {
    uint32_t magic;
    uint32_t seq;
    uint32_t cmd;
    uint32_t m, k, n;
    uint32_t offset;      /* byte offset inside shared DMA data arena */
    uint32_t length;      /* total payload bytes at offset */
};

#define NNPI_RPC_ASSERT(name, cond) typedef char nnpi_rpc_assert_##name[(cond) ? 1 : -1]
NNPI_RPC_ASSERT(wire_hdr,  sizeof(struct nnpi_rpc_wire_hdr) == 32);
NNPI_RPC_ASSERT(request,   sizeof(struct nnpi_rpc_request) == 64);
NNPI_RPC_ASSERT(response,  sizeof(struct nnpi_rpc_response) == 64);
NNPI_RPC_ASSERT(ring_desc, sizeof(struct nnpi_rpc_ring_desc) == 32);
#undef NNPI_RPC_ASSERT

static inline int nnpi_rpc_tensor_bytes(uint32_t cmd, uint32_t m, uint32_t k, uint32_t n,
                                        uint32_t *a_bytes, uint32_t *b_bytes, uint32_t *c_bytes)
{
    uint64_t esz, a, b, c;
    if (!a_bytes || !b_bytes || !c_bytes)
        return NNPI_RPC_ERR_INVALID;
    if (cmd == NNPI_RPC_CMD_PING || cmd == NNPI_RPC_CMD_QUIT) {
        *a_bytes = 0; *b_bytes = 0; *c_bytes = 0;
        return (m == 0 && k == 0 && n == 0) ? NNPI_RPC_OK : NNPI_RPC_ERR_INVALID;
    }
    if (cmd == NNPI_RPC_CMD_GEMM_FP16)
        esz = 2U;
    else if (cmd == NNPI_RPC_CMD_GEMM_INT8)
        esz = 1U;
    else
        return NNPI_RPC_ERR_INVALID;

    if (m == 0 || k == 0 || n == 0 ||
        m > NNPI_RPC_MAX_DIM || k > NNPI_RPC_MAX_DIM || n > NNPI_RPC_MAX_DIM)
        return NNPI_RPC_ERR_INVALID;

    a = (uint64_t)m * (uint64_t)k * esz;
    b = (uint64_t)k * (uint64_t)n * esz;
    c = (uint64_t)m * (uint64_t)n * 4ULL;
    if (a > NNPI_RPC_MAX_TENSOR_BYTES || b > NNPI_RPC_MAX_TENSOR_BYTES || c > NNPI_RPC_MAX_TENSOR_BYTES)
        return NNPI_RPC_ERR_OVERFLOW;

    *a_bytes = (uint32_t)a;
    *b_bytes = (uint32_t)b;
    *c_bytes = (uint32_t)c;
    return NNPI_RPC_OK;
}

static inline int nnpi_rpc_request_valid(const struct nnpi_rpc_request *r, size_t n)
{
    uint32_t ea = 0, eb = 0, ec = 0;
    if (!r || n != sizeof(*r))
        return NNPI_RPC_ERR_INVALID;
    if (r->version != NNPI_RPC_ABI_VERSION || r->size != sizeof(*r))
        return NNPI_RPC_ERR_INVALID;
    if (r->flags != 0 || r->reserved != 0)
        return NNPI_RPC_ERR_INVALID;
    if (nnpi_rpc_tensor_bytes(r->cmd, r->m, r->k, r->n, &ea, &eb, &ec) != NNPI_RPC_OK)
        return NNPI_RPC_ERR_INVALID;
    if (r->a_bytes != ea || r->b_bytes != eb || r->c_bytes != ec)
        return NNPI_RPC_ERR_INVALID;
    return NNPI_RPC_OK;
}

static inline int nnpi_rpc_wire_hdr_valid(const struct nnpi_rpc_wire_hdr *h)
{
    uint32_t ea = 0, eb = 0, ec = 0;
    uint64_t sum;
    if (!h || h->magic != NNPI_RPC_MAGIC || h->version != NNPI_RPC_ABI_VERSION)
        return NNPI_RPC_ERR_INVALID;
    if (nnpi_rpc_tensor_bytes(h->cmd, h->m, h->k, h->n, &ea, &eb, &ec) != NNPI_RPC_OK)
        return NNPI_RPC_ERR_INVALID;
    sum = (uint64_t)ea + (uint64_t)eb;
    if (h->cmd == NNPI_RPC_CMD_PING || h->cmd == NNPI_RPC_CMD_QUIT)
        return (h->payload_len == 0) ? NNPI_RPC_OK : NNPI_RPC_ERR_INVALID;
    return (h->payload_len == sum) ? NNPI_RPC_OK : NNPI_RPC_ERR_INVALID;
}

static inline uint32_t nnpi_rpc_chunk_count(uint32_t total_bytes, uint32_t chunk_max)
{
    if (total_bytes == 0 || chunk_max == 0)
        return 0;
    return (total_bytes + chunk_max - 1U) / chunk_max;
}

#endif /* NNPI_RPC_ABI_H */
