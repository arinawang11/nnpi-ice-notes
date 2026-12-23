/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NNPI_RPC_POLICY_H
#define NNPI_RPC_POLICY_H

#include <stdint.h>
#include "nnpi_rpc_abi.h"

/* Pure, bounded state machine for the dual-plane RPC data channel.
 * No WDK/Linux dependencies so it compiles identically in MSVC/WDK and gcc. */

enum nnpi_rpc_phase {
    NNPI_RPC_PHASE_IDLE      = 0,
    NNPI_RPC_PHASE_CONNECTED = 1,
    NNPI_RPC_PHASE_INFLIGHT  = 2,
    NNPI_RPC_PHASE_DONE      = 3,
    NNPI_RPC_PHASE_FAULT     = 4
};

struct nnpi_rpc_state {
    uint64_t generation;
    uint64_t epoch;
    uint32_t phase;
    uint32_t last_status;
    uint32_t active_seq;
    uint32_t completed_ops;
    uint32_t fault_count;
    uint32_t closing;
    uint32_t active_cores; /* 4 on NNP-I 1150 (ICE0..ICE3) */
    uint32_t dma_pinned;   /* remains 1 while card may still reference DMA */
};

static inline void nnpi_rpc_state_init(struct nnpi_rpc_state *s,
                                       uint64_t generation, uint64_t epoch)
{
    if (!s) return;
    s->generation = generation;
    s->epoch = epoch;
    s->phase = NNPI_RPC_PHASE_IDLE;
    s->last_status = NNPI_RPC_OK;
    s->active_seq = 0;
    s->completed_ops = 0;
    s->fault_count = 0;
    s->closing = 0;
    s->active_cores = 4U;
    s->dma_pinned = 0;
}

static inline uint32_t nnpi_rpc_on_connect(struct nnpi_rpc_state *s)
{
    if (!s || s->closing) return NNPI_RPC_ERR_CLOSING;
    if (s->phase == NNPI_RPC_PHASE_FAULT) return NNPI_RPC_ERR_NOT_READY;
    s->phase = NNPI_RPC_PHASE_CONNECTED;
    s->dma_pinned = 1U;
    s->last_status = NNPI_RPC_OK;
    return NNPI_RPC_OK;
}

static inline uint32_t nnpi_rpc_can_submit(const struct nnpi_rpc_state *s,
                                           const struct nnpi_rpc_request *r,
                                           size_t req_len)
{
    uint32_t v;
    if (!s || !r) return NNPI_RPC_ERR_INVALID;
    if (s->closing) return NNPI_RPC_ERR_CLOSING;
    v = (uint32_t)nnpi_rpc_request_valid(r, req_len);
    if (v != NNPI_RPC_OK) return v;
    if (r->generation != s->generation || r->epoch != s->epoch)
        return NNPI_RPC_ERR_IDENTITY;
    if (s->phase == NNPI_RPC_PHASE_INFLIGHT)
        return NNPI_RPC_ERR_BUSY;
    if (s->phase != NNPI_RPC_PHASE_CONNECTED && s->phase != NNPI_RPC_PHASE_DONE)
        return NNPI_RPC_ERR_NOT_READY;
    return NNPI_RPC_OK;
}

static inline uint32_t nnpi_rpc_on_submit(struct nnpi_rpc_state *s,
                                          const struct nnpi_rpc_request *r,
                                          size_t req_len)
{
    uint32_t rc = nnpi_rpc_can_submit(s, r, req_len);
    if (rc != NNPI_RPC_OK) {
        if (s) s->last_status = rc;
        return rc;
    }
    s->active_seq = r->seq;
    s->phase = NNPI_RPC_PHASE_INFLIGHT;
    s->last_status = NNPI_RPC_OK;
    return NNPI_RPC_OK;
}

static inline uint32_t nnpi_rpc_on_complete(struct nnpi_rpc_state *s,
                                            uint32_t seq, uint32_t status)
{
    if (!s) return NNPI_RPC_ERR_INVALID;
    if (s->phase != NNPI_RPC_PHASE_INFLIGHT || seq != s->active_seq) {
        s->fault_count++;
        s->phase = NNPI_RPC_PHASE_FAULT;
        s->last_status = NNPI_RPC_ERR_INVALID;
        return NNPI_RPC_ERR_INVALID;
    }
    s->last_status = status;
    if (status == NNPI_RPC_OK) {
        s->phase = NNPI_RPC_PHASE_DONE;
        s->completed_ops++;
    } else {
        s->fault_count++;
        s->phase = NNPI_RPC_PHASE_FAULT;
    }
    return status;
}

static inline void nnpi_rpc_on_closing(struct nnpi_rpc_state *s)
{
    if (!s) return;
    s->closing = 1U;
    /* Keep dma_pinned=1 if a request is still inflight until FLR/stop confirms. */
    if (s->phase != NNPI_RPC_PHASE_INFLIGHT)
        s->dma_pinned = 0;
}

#endif /* NNPI_RPC_POLICY_H */
