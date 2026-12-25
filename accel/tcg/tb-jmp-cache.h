/*
 * The per-CPU TranslationBlock jump cache.
 *
 *  Copyright (c) 2003 Fabrice Bellard
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ACCEL_TCG_TB_JMP_CACHE_H
#define ACCEL_TCG_TB_JMP_CACHE_H

#include "qemu/rcu.h"
#include "exec/cpu-common.h"

#define TB_JMP_CACHE_BITS 16
#define TB_JMP_CACHE_SIZE (1 << TB_JMP_CACHE_BITS)

/*
 * Invalidated in parallel; all accesses to 'tb' must be atomic.
 * A valid entry is read/written by a single CPU, therefore there is
 * no need for qatomic_rcu_read() and pc is always consistent with a
 * non-NULL value of 'tb'.  Strictly speaking pc is only needed for
 * CF_PCREL, but it's used always for simplicity.
 */
typedef struct CPUJumpCache {
    struct rcu_head rcu;
    /* Only the owning CPU touches this over-approximation. Remote and page
     * invalidations clear pointers, never these bits. A bit is set before
     * publishing either way, and reset only by an owner-thread TLB flush. */
    uint64_t occupied[TB_JMP_CACHE_SIZE / 64];
    struct {
        TranslationBlock *tb;
        vaddr pc;
    } array[TB_JMP_CACHE_SIZE], victim[TB_JMP_CACHE_SIZE];
} CPUJumpCache;

/* One vCPU inserts; invalidation uses atomic TB pointers in both ways. */
static inline void tb_jmp_cache_insert(CPUJumpCache *jc, unsigned h,
                                       vaddr pc, TranslationBlock *tb)
{
    TranslationBlock *old = qatomic_read(&jc->array[h].tb);
    jc->occupied[h / 64] |= UINT64_C(1) << (h % 64);
    if (old) {
        jc->victim[h].pc = jc->array[h].pc;
        qatomic_set(&jc->victim[h].tb, old);
    }
    jc->array[h].pc = pc;
    qatomic_set(&jc->array[h].tb, tb);
}

/* Owner-thread TLB invalidation; global/remote invalidation stays unchanged. */
void tcg_flush_jmp_cache_tlb(CPUState *cpu);

#endif /* ACCEL_TCG_TB_JMP_CACHE_H */
