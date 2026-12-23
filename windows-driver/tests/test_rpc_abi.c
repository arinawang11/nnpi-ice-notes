/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../include/nnpi_rpc_abi.h"
#include "../include/nnpi_rpc_policy.h"

int main(void)
{
    struct nnpi_rpc_state s;
    struct nnpi_rpc_request req;
    struct nnpi_rpc_wire_hdr hdr;
    uint32_t a, b, c;

    /* 1. Tensor sizing checks */
    assert(nnpi_rpc_tensor_bytes(NNPI_RPC_CMD_GEMM_FP16, 128, 128, 128, &a, &b, &c) == NNPI_RPC_OK);
    assert(a == 32768 && b == 32768 && c == 65536);
    assert(nnpi_rpc_tensor_bytes(NNPI_RPC_CMD_GEMM_INT8, 64, 128, 256, &a, &b, &c) == NNPI_RPC_OK);
    assert(a == 8192 && b == 32768 && c == 65536);
    assert(nnpi_rpc_tensor_bytes(NNPI_RPC_CMD_PING, 0, 0, 0, &a, &b, &c) == NNPI_RPC_OK);
    assert(a == 0 && b == 0 && c == 0);
    assert(nnpi_rpc_tensor_bytes(NNPI_RPC_CMD_GEMM_FP16, 0, 64, 64, &a, &b, &c) == NNPI_RPC_ERR_INVALID);
    assert(nnpi_rpc_tensor_bytes(NNPI_RPC_CMD_GEMM_FP16, 2048, 64, 64, &a, &b, &c) == NNPI_RPC_ERR_INVALID);
    assert(nnpi_rpc_tensor_bytes(NNPI_RPC_CMD_GEMM_FP16, 1024, 1024, 1024, &a, &b, &c) == NNPI_RPC_OK);

    /* 2. Request validation */
    memset(&req, 0, sizeof(req));
    req.version = NNPI_RPC_ABI_VERSION;
    req.size = sizeof(req);
    req.generation = 7;
    req.epoch = 3;
    req.cmd = NNPI_RPC_CMD_GEMM_FP16;
    req.seq = 42;
    req.m = 128; req.k = 128; req.n = 128;
    req.a_bytes = 32768; req.b_bytes = 32768; req.c_bytes = 65536;
    assert(nnpi_rpc_request_valid(&req, sizeof(req)) == NNPI_RPC_OK);
    req.flags = 1;
    assert(nnpi_rpc_request_valid(&req, sizeof(req)) == NNPI_RPC_ERR_INVALID);
    req.flags = 0;
    req.c_bytes = 4;
    assert(nnpi_rpc_request_valid(&req, sizeof(req)) == NNPI_RPC_ERR_INVALID);
    req.c_bytes = 65536;

    /* 3. Wire header validation & chunking */
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = NNPI_RPC_MAGIC;
    hdr.version = NNPI_RPC_ABI_VERSION;
    hdr.cmd = NNPI_RPC_CMD_GEMM_INT8;
    hdr.seq = 9;
    hdr.m = 64; hdr.k = 128; hdr.n = 256;
    hdr.payload_len = 8192 + 32768;
    assert(nnpi_rpc_wire_hdr_valid(&hdr) == NNPI_RPC_OK);
    assert(nnpi_rpc_chunk_count(hdr.payload_len, NNPI_RPC_FRAME_MAX_BYTES) == 10U);
    hdr.magic = 0;
    assert(nnpi_rpc_wire_hdr_valid(&hdr) == NNPI_RPC_ERR_INVALID);

    /* 4. Policy state machine */
    nnpi_rpc_state_init(&s, 7, 3);
    assert(s.phase == NNPI_RPC_PHASE_IDLE && s.active_cores == 4U);
    assert(nnpi_rpc_on_submit(&s, &req, sizeof(req)) == NNPI_RPC_ERR_NOT_READY);
    assert(nnpi_rpc_on_connect(&s) == NNPI_RPC_OK);
    assert(s.dma_pinned == 1U);
    assert(nnpi_rpc_on_submit(&s, &req, sizeof(req)) == NNPI_RPC_OK);
    assert(s.phase == NNPI_RPC_PHASE_INFLIGHT);
    assert(nnpi_rpc_on_submit(&s, &req, sizeof(req)) == NNPI_RPC_ERR_BUSY);

    /* Reject stale generation/epoch */
    req.epoch = 99;
    assert(nnpi_rpc_can_submit(&s, &req, sizeof(req)) == NNPI_RPC_ERR_IDENTITY);
    req.epoch = 3;

    /* Complete inflight request */
    assert(nnpi_rpc_on_complete(&s, 42, NNPI_RPC_OK) == NNPI_RPC_OK);
    assert(s.phase == NNPI_RPC_PHASE_DONE && s.completed_ops == 1U);

    /* Closing with inflight keeps DMA pinned */
    req.seq = 43;
    assert(nnpi_rpc_on_submit(&s, &req, sizeof(req)) == NNPI_RPC_OK);
    nnpi_rpc_on_closing(&s);
    assert(s.closing == 1U && s.dma_pinned == 1U);
    assert(nnpi_rpc_can_submit(&s, &req, sizeof(req)) == NNPI_RPC_ERR_CLOSING);

    /* Sequence mismatch faults the state machine */
    assert(nnpi_rpc_on_complete(&s, 999, NNPI_RPC_OK) == NNPI_RPC_ERR_INVALID);
    assert(s.phase == NNPI_RPC_PHASE_FAULT && s.fault_count == 1U);

    printf("test_rpc_abi: all checks passed\n");
    return 0;
}
