/*
 *  emulator main execution loop
 *
 *  Copyright (c) 2003-2005 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/qemu-print.h"
#include "qapi/error.h"
#include "qapi/type-helpers.h"
#include "hw/core/cpu.h"
#include "accel/tcg/cpu-loop.h"
#include "accel/tcg/cpu-ops.h"
#include "accel/tcg/helper-retaddr.h"
#include "trace.h"
#include "disas/disas.h"
#include "exec/cpu-interrupt.h"
#include "exec/page-protection.h"
#include "exec/mmap-lock.h"
#include "exec/translation-block.h"
#include "tcg/tcg.h"
#include "qemu/atomic.h"
#include "qemu/rcu.h"
#include "exec/log.h"
#include "qemu/main-loop.h"
#include "exec/icount.h"
#include "exec/replay-core.h"
#include "system/tcg.h"
#include "system/tc4x_timeline.h"
#include "exec/helper-proto-common.h"
#include "tcg-accel-ops.h"
#include "tb-jmp-cache.h"
#include "tb-hash.h"
#include "tb-context.h"
#include "tb-internal.h"
#include "internal-common.h"
#if !defined(CONFIG_USER_ONLY)
#include "accel/tcg/iommu.h"
#endif

/* -icount align implementation. */

typedef struct SyncClocks {
    int64_t diff_clk;
    int64_t last_cpu_icount;
    int64_t realtime_clock;
} SyncClocks;

#if !defined(CONFIG_USER_ONLY)
/* Allow the guest to have a max 3ms advance.
 * The difference between the 2 clocks could therefore
 * oscillate around 0.
 */
#define VM_CLOCK_ADVANCE 3000000
#define THRESHOLD_REDUCE 1.5
#define MAX_DELAY_PRINT_RATE 2000000000LL
#define MAX_NB_PRINTS 100

int64_t max_delay;
int64_t max_advance;

static void align_clocks(SyncClocks *sc, CPUState *cpu)
{
    int64_t cpu_icount;

    if (!icount_align_option) {
        return;
    }

    cpu_icount = cpu->icount_extra + cpu->neg.icount_decr.u16.low;
    sc->diff_clk += icount_to_ns(sc->last_cpu_icount - cpu_icount);
    sc->last_cpu_icount = cpu_icount;

    if (sc->diff_clk > VM_CLOCK_ADVANCE) {
#ifndef _WIN32
        struct timespec sleep_delay, rem_delay;
        sleep_delay.tv_sec = sc->diff_clk / 1000000000LL;
        sleep_delay.tv_nsec = sc->diff_clk % 1000000000LL;
        if (nanosleep(&sleep_delay, &rem_delay) < 0) {
            sc->diff_clk = rem_delay.tv_sec * 1000000000LL + rem_delay.tv_nsec;
        } else {
            sc->diff_clk = 0;
        }
#else
        Sleep(sc->diff_clk / SCALE_MS);
        sc->diff_clk = 0;
#endif
    }
}

static void print_delay(const SyncClocks *sc)
{
    static float threshold_delay;
    static int64_t last_realtime_clock;
    static int nb_prints;

    if (icount_align_option &&
        sc->realtime_clock - last_realtime_clock >= MAX_DELAY_PRINT_RATE &&
        nb_prints < MAX_NB_PRINTS) {
        if ((-sc->diff_clk / (float)1000000000LL > threshold_delay) ||
            (-sc->diff_clk / (float)1000000000LL <
             (threshold_delay - THRESHOLD_REDUCE))) {
            threshold_delay = (-sc->diff_clk / 1000000000LL) + 1;
            qemu_printf("Warning: The guest is now late by %.1f to %.1f seconds\n",
                        threshold_delay - 1,
                        threshold_delay);
            nb_prints++;
            last_realtime_clock = sc->realtime_clock;
        }
    }
}

static void init_delay_params(SyncClocks *sc, CPUState *cpu)
{
    static int64_t last_trace_realtime;

    if (!icount_align_option) {
        return;
    }
    sc->realtime_clock = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL_RT);
    sc->diff_clk = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - sc->realtime_clock;
    sc->last_cpu_icount
        = cpu->icount_extra + cpu->neg.icount_decr.u16.low;
    if (sc->diff_clk < max_delay) {
        max_delay = sc->diff_clk;
    }
    if (sc->diff_clk > max_advance) {
        max_advance = sc->diff_clk;
    }

    /* Print every 2s max if the guest is late. We limit the number
       of printed messages to NB_PRINT_MAX(currently 100) */
    print_delay(sc);

    if (getenv("TC4X_ICOUNT_TRACE") &&
        sc->realtime_clock - last_trace_realtime >= NANOSECONDS_PER_SECOND) {
        fprintf(stderr,
                "TC4X_ICOUNT_TRACE virtual=%" PRId64
                " realtime=%" PRId64 " diff=%" PRId64
                " max_delay=%" PRId64 " max_advance=%" PRId64 "\n",
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                sc->realtime_clock, sc->diff_clk,
                max_delay, max_advance);
        last_trace_realtime = sc->realtime_clock;
    }
}
#else
static void align_clocks(SyncClocks *sc, const CPUState *cpu)
{
}

static void init_delay_params(SyncClocks *sc, const CPUState *cpu)
{
}
#endif /* CONFIG USER ONLY */

struct tb_desc {
    TCGTBCPUState s;
    CPUArchState *env;
    tb_page_addr_t page_addr0;
};

/* Isolated bounded cold-start observer; never executes extra guest code. */
#if defined(__linux__) && !defined(CONFIG_USER_ONLY)
static bool boot_tb_trace_enabled;
static struct {
    int64_t host, thread, virt;
    uint64_t pc;
    unsigned kind, flags;
} boot_tb_trace[256];
static unsigned boot_tb_trace_count;

static void boot_tb_trace_dump(void)
{
    for (unsigned i = 0; i < boot_tb_trace_count; i++) {
        fprintf(stderr, "BOOTTB i=%u kind=%u pc=%08" PRIx64
                " host=%" PRId64 " thread=%" PRId64 " virt=%" PRId64 " flags=%u\n",
                i, boot_tb_trace[i].kind, boot_tb_trace[i].pc,
                boot_tb_trace[i].host, boot_tb_trace[i].thread,
                boot_tb_trace[i].virt, boot_tb_trace[i].flags);
    }
}

static void __attribute__((constructor)) boot_tb_trace_init(void)
{
    boot_tb_trace_enabled = getenv("TC4X_BOOT_TB_TRACE") != NULL;
    if (boot_tb_trace_enabled) { atexit(boot_tb_trace_dump); }
}

static void boot_tb_event(CPUState *cpu, unsigned kind, uint64_t pc)
{
    struct timespec h, t;
    unsigned n;
    int64_t virt;
    if (!boot_tb_trace_enabled || cpu->cpu_index != 0 ||
        boot_tb_trace_count == ARRAY_SIZE(boot_tb_trace)) { return; }
    virt = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (virt > 50000000) { return; }
    clock_gettime(CLOCK_MONOTONIC, &h);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    n = boot_tb_trace_count++;
    boot_tb_trace[n].host = h.tv_sec * 1000000000LL + h.tv_nsec;
    boot_tb_trace[n].thread = t.tv_sec * 1000000000LL + t.tv_nsec;
    boot_tb_trace[n].virt = virt;
    boot_tb_trace[n].pc = pc;
    boot_tb_trace[n].kind = kind;
    boot_tb_trace[n].flags = cpu->cc->tcg_ops->get_tb_cpu_state(cpu).flags;
}
#else
static void boot_tb_event(CPUState *cpu, unsigned kind, uint64_t pc) { }
#endif

static bool tb_lookup_cmp(const void *p, const void *d)
{
    const TranslationBlock *tb = p;
    const struct tb_desc *desc = d;

    if ((tb_cflags(tb) & CF_PCREL || tb->pc == desc->s.pc) &&
        tb_page_addr0(tb) == desc->page_addr0 &&
        tb->cs_base == desc->s.cs_base &&
        tb->flags == desc->s.flags &&
        tb_cflags(tb) == desc->s.cflags) {
        /* check next page if needed */
        tb_page_addr_t tb_phys_page1 = tb_page_addr1(tb);
        if (tb_phys_page1 == -1) {
            return true;
        } else {
            tb_page_addr_t phys_page1;
            vaddr virt_page1;

            /*
             * We know that the first page matched, and an otherwise valid TB
             * encountered an incomplete instruction at the end of that page,
             * therefore we know that generating a new TB from the current PC
             * must also require reading from the next page -- even if the
             * second pages do not match, and therefore the resulting insn
             * is different for the new TB.  Therefore any exception raised
             * here by the faulting lookup is not premature.
             */
            virt_page1 = TARGET_PAGE_ALIGN(desc->s.pc);
            phys_page1 = get_page_addr_code(desc->env, virt_page1);
            if (tb_phys_page1 == phys_page1) {
                return true;
            }
        }
    }
    return false;
}

static TranslationBlock *tb_htable_lookup(CPUState *cpu, TCGTBCPUState s)
{
    tb_page_addr_t phys_pc;
    struct tb_desc desc;
    uint32_t h;

    desc.s = s;
    desc.env = cpu_env(cpu);
    phys_pc = get_page_addr_code(desc.env, s.pc);
    if (phys_pc == -1) {
        return NULL;
    }
    desc.page_addr0 = phys_pc;
    h = tb_hash_func(phys_pc, (s.cflags & CF_PCREL ? 0 : s.pc),
                     s.flags, s.cs_base, s.cflags);
    return qht_lookup_custom(&tb_ctx.htable, &desc, h, tb_lookup_cmp);
}

/**
 * tb_lookup:
 * @cpu: CPU that will execute the returned translation block
 * @pc: guest PC
 * @cs_base: arch-specific value associated with translation block
 * @flags: arch-specific translation block flags
 * @cflags: CF_* flags
 *
 * Look up a translation block inside the QHT using @pc, @cs_base, @flags and
 * @cflags. Uses @cpu's tb_jmp_cache. Might cause an exception, so have a
 * longjmp destination ready.
 *
 * Returns: an existing translation block or NULL.
 */
/* Isolated counters: one writer per vCPU; emitted only during exit. */
static bool diagnostic_cache_count;
static uint64_t diagnostic_victim_hits[8];
static struct {
    uint64_t total, hit, empty, pc, flags, cflags, base, absent;
} QEMU_ALIGNED(64) diagnostic_cache[8];
static void diagnostic_cache_dump(void)
{
    for (unsigned i = 0; i < ARRAY_SIZE(diagnostic_cache); i++) {
        fprintf(stderr, "TBVICTIM cpu=%u hit=%" PRIu64 "\n",
                i, diagnostic_victim_hits[i]);
        fprintf(stderr, "TBCACHE cpu=%u total=%" PRIu64 " hit=%" PRIu64
                " empty=%" PRIu64 " pc=%" PRIu64 " flags=%" PRIu64
                " cflags=%" PRIu64 " base=%" PRIu64 " absent=%" PRIu64 "\n",
                i, diagnostic_cache[i].total, diagnostic_cache[i].hit,
                diagnostic_cache[i].empty, diagnostic_cache[i].pc,
                diagnostic_cache[i].flags, diagnostic_cache[i].cflags,
                diagnostic_cache[i].base, diagnostic_cache[i].absent);
    }
}

/* The cached TB remains RCU-protected. These fields are immutable except
 * cflags, which must still be read atomically to reject CF_INVALID. Compare
 * the full key without a dependent conditional branch for every field. */
static inline bool tb_cached_state_matches(const TranslationBlock *tb,
                                           TCGTBCPUState s)
{
    uint64_t mismatch = tb->cs_base ^ s.cs_base;

    mismatch |= tb->flags ^ s.flags;
    mismatch |= tb_cflags(tb) ^ s.cflags;
    return mismatch == 0;
}

static inline TranslationBlock *tb_lookup(CPUState *cpu, TCGTBCPUState s)
{
    TranslationBlock *tb;
    CPUJumpCache *jc;
    uint32_t hash;

    /* we should never be trying to look up an INVALID tb */
    tcg_debug_assert(!(s.cflags & CF_INVALID));

    hash = tb_jmp_cache_hash_func(s.pc);
    jc = cpu->tb_jmp_cache;

    tb = qatomic_read(&jc->array[hash].tb);
    if (diagnostic_cache_count && cpu->cpu_index < ARRAY_SIZE(diagnostic_cache)) {
        unsigned i = cpu->cpu_index;
        diagnostic_cache[i].total++;
        if (!tb) { diagnostic_cache[i].empty++; }
        else if (jc->array[hash].pc != s.pc) { diagnostic_cache[i].pc++; }
        else if (tb->cs_base != s.cs_base) { diagnostic_cache[i].base++; }
        else if (tb->flags != s.flags) { diagnostic_cache[i].flags++; }
        else if (tb_cflags(tb) != s.cflags) { diagnostic_cache[i].cflags++; }
        else { diagnostic_cache[i].hit++; }
    }
    if (likely(tb &&
               jc->array[hash].pc == s.pc &&
               tb_cached_state_matches(tb, s))) {
        goto hit;
    }

    tb = qatomic_read(&jc->victim[hash].tb);
    if (tb && jc->victim[hash].pc == s.pc &&
        tb_cached_state_matches(tb, s)) {
        if (diagnostic_cache_count && cpu->cpu_index < 8) {
            diagnostic_victim_hits[cpu->cpu_index]++;
        }
        goto hit;
    }

    tb = tb_htable_lookup(cpu, s);
    if (tb == NULL) {
        if (diagnostic_cache_count && cpu->cpu_index < ARRAY_SIZE(diagnostic_cache)) {
            diagnostic_cache[cpu->cpu_index].absent++;
        }
        return NULL;
    }

    tb_jmp_cache_insert(jc, hash, s.pc, tb);

hit:
    /*
     * As long as tb is not NULL, the contents are consistent.  Therefore,
     * the virtual PC has to match for non-CF_PCREL translations.
     */
    assert((tb_cflags(tb) & CF_PCREL) || tb->pc == s.pc);
    return tb;
}

static void log_cpu_exec(vaddr pc, CPUState *cpu,
                         const TranslationBlock *tb)
{
    if (qemu_log_in_addr_range(pc)) {
        qemu_log_mask(CPU_LOG_EXEC,
                      "Trace %d: %p [%08" PRIx64
                      "/%016" VADDR_PRIx "/%08x/%08x] %s\n",
                      cpu->cpu_index, tb->tc.ptr, tb->cs_base, pc,
                      tb->flags, tb->cflags, lookup_symbol(pc));

        if (qemu_loglevel_mask(CPU_LOG_TB_CPU)) {
            FILE *logfile = qemu_log_trylock();
            if (logfile) {
                int flags = CPU_DUMP_CCOP;

                if (qemu_loglevel_mask(CPU_LOG_TB_FPU)) {
                    flags |= CPU_DUMP_FPU;
                }
                if (qemu_loglevel_mask(CPU_LOG_TB_VPU)) {
                    flags |= CPU_DUMP_VPU;
                }
                cpu_dump_state(cpu, logfile, flags);
                qemu_log_unlock(logfile);
            }
        }
    }
}

static bool check_for_breakpoints_slow(CPUState *cpu, vaddr pc,
                                       uint32_t *cflags)
{
    CPUBreakpoint *bp;
    bool match_page = false;

    /*
     * Singlestep overrides breakpoints.
     * This requirement is visible in the record-replay tests, where
     * we would fail to make forward progress in reverse-continue.
     *
     * TODO: gdb singlestep should only override gdb breakpoints,
     * so that one could (gdb) singlestep into the guest kernel's
     * architectural breakpoint handler.
     */
    if (cpu_single_stepping(cpu)) {
        return false;
    }

    QTAILQ_FOREACH(bp, &cpu->breakpoints, entry) {
        /*
         * If we have an exact pc match, trigger the breakpoint.
         * Otherwise, note matches within the page.
         */
        if (pc == bp->pc) {
            bool match_bp = false;

            if (bp->flags & BP_GDB) {
                match_bp = true;
            } else if (bp->flags & BP_CPU) {
#ifdef CONFIG_USER_ONLY
                g_assert_not_reached();
#else
                const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
                assert(tcg_ops->debug_check_breakpoint);
                match_bp = tcg_ops->debug_check_breakpoint(cpu);
#endif
            }

            if (match_bp) {
                cpu->exception_index = EXCP_DEBUG;
                return true;
            }
        } else if (((pc ^ bp->pc) & TARGET_PAGE_MASK) == 0) {
            match_page = true;
        }
    }

    /*
     * Within the same page as a breakpoint, single-step,
     * returning to helper_lookup_tb_ptr after each insn looking
     * for the actual breakpoint.
     *
     * TODO: Perhaps better to record all of the TBs associated
     * with a given virtual page that contains a breakpoint, and
     * then invalidate them when a new overlapping breakpoint is
     * set on the page.  Non-overlapping TBs would not be
     * invalidated, nor would any TB need to be invalidated as
     * breakpoints are removed.
     */
    if (match_page) {
        *cflags = (*cflags & ~CF_COUNT_MASK) | CF_NO_GOTO_TB | CF_BP_PAGE | 1;
    }
    return false;
}

static inline bool check_for_breakpoints(CPUState *cpu, vaddr pc,
                                         uint32_t *cflags)
{
    return unlikely(!QTAILQ_EMPTY(&cpu->breakpoints)) &&
        check_for_breakpoints_slow(cpu, pc, cflags);
}

/**
 * helper_lookup_tb_ptr: quick check for next tb
 * @env: current cpu state
 *
 * Look for an existing TB matching the current cpu state.
 * If found, return the code pointer.  If not found, return
 * the tcg epilogue so that we return into cpu_tb_exec.
 */
static const void * __attribute__((noinline))
tcg_lookup_tb_ptr_full(CPUState *cpu, vaddr pc, uint64_t cs_base,
                      uint32_t flags, uint32_t cflags)
{
    TCGTBCPUState s = {
        .pc = pc, .flags = flags, .cflags = cflags, .cs_base = cs_base,
    };
    TranslationBlock *tb;

    /*
     * By definition we've just finished a TB, so I/O is OK.
     * Avoid the possibility of calling cpu_io_recompile() if
     * a page table walk triggered by tb_lookup() calling
     * probe_access_internal() happens to touch an MMIO device.
     * The next TB, if we chain to it, will clear the flag again.
     */
    cpu->neg.can_do_io = true;

    if (check_for_breakpoints(cpu, s.pc, &s.cflags)) {
        cpu_loop_exit(cpu);
    }

    tb = tb_lookup(cpu, s);
    if (tb == NULL) {
        return tcg_code_gen_epilogue;
    }

    if (qemu_loglevel_mask(CPU_LOG_TB_CPU | CPU_LOG_EXEC)) {
        log_cpu_exec(s.pc, cpu, tb);
    }

    return tb->tc.ptr;
}

/* Keep the normal hit path independent of diagnostic and miss-path
 * register requirements. This is the same per-vCPU cache and full key;
 * no extra pointer lifetime, replacement policy or permission cache exists.
 * Breakpoints, execution logging and statistics use the unchanged full path.
 */
const void *tcg_lookup_tb_ptr_from_state(CPUState *cpu, TCGTBCPUState s)
{
    CPUJumpCache *jc;
    TranslationBlock *tb;
    unsigned hash;

    if (unlikely(diagnostic_cache_count ||
                 !QTAILQ_EMPTY(&cpu->breakpoints) ||
                 qemu_loglevel_mask(CPU_LOG_TB_CPU | CPU_LOG_EXEC))) {
        return tcg_lookup_tb_ptr_full(cpu, s.pc, s.cs_base,
                                      s.flags, s.cflags);
    }

    /* The original full path also sets this before a possible page walk. */
    cpu->neg.can_do_io = true;
    tcg_debug_assert(!(s.cflags & CF_INVALID));
    jc = cpu->tb_jmp_cache;
    hash = tb_jmp_cache_hash_func(s.pc);
    tb = qatomic_read(&jc->array[hash].tb);
    if (likely(tb && jc->array[hash].pc == s.pc &&
               tb_cached_state_matches(tb, s))) {
        goto hit;
    }
    tb = qatomic_read(&jc->victim[hash].tb);
    if (tb && jc->victim[hash].pc == s.pc &&
        tb_cached_state_matches(tb, s)) {
        goto hit;
    }
    /* The owner is the only cache inserter. The full retry preserves all
     * original fault, debug, page-walk and global-lookup behavior on a miss.
     */
    return tcg_lookup_tb_ptr_full(cpu, s.pc, s.cs_base,
                                      s.flags, s.cflags);

hit:
    assert((tb_cflags(tb) & CF_PCREL) || tb->pc == s.pc);
    return tb->tc.ptr;
}

const void *HELPER(lookup_tb_ptr)(CPUArchState *env)
{
    CPUState *cpu = env_cpu(env);
    TCGTBCPUState s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);

    s.cflags = curr_cflags(cpu);
    return tcg_lookup_tb_ptr_from_state(cpu, s);
}

/* Return the current PC from CPU, which may be cached in TB. */
static vaddr log_pc(CPUState *cpu, const TranslationBlock *tb)
{
    if (tb_cflags(tb) & CF_PCREL) {
        return cpu->cc->get_pc(cpu);
    } else {
        return tb->pc;
    }
}

/* Execute a TB, and fix up the CPU state afterwards if necessary */
/*
 * Disable CFI checks.
 * TCG creates binary blobs at runtime, with the transformed code.
 * A TB is a blob of binary code, created at runtime and called with an
 * indirect function call. Since such function did not exist at compile time,
 * the CFI runtime has no way to verify its signature and would fail.
 * TCG is not considered a security-sensitive part of QEMU so this does not
 * affect the impact of CFI in environment with high security requirements
 */
static inline TranslationBlock * QEMU_DISABLE_CFI
cpu_tb_exec(CPUState *cpu, TranslationBlock *itb, int *tb_exit)
{
    uintptr_t ret;
    TranslationBlock *last_tb;
    const void *tb_ptr = itb->tc.ptr;

    if (qemu_loglevel_mask(CPU_LOG_TB_CPU | CPU_LOG_EXEC)) {
        log_cpu_exec(log_pc(cpu, itb), cpu, itb);
    }

    qemu_thread_jit_execute();
    ret = tcg_qemu_tb_exec(cpu_env(cpu), tb_ptr);
    cpu->neg.can_do_io = true;
    qemu_plugin_disable_mem_helpers(cpu);
    /*
     * TODO: Delay swapping back to the read-write region of the TB
     * until we actually need to modify the TB.  The read-only copy,
     * coming from the rx region, shares the same host TLB entry as
     * the code that executed the exit_tb opcode that arrived here.
     * If we insist on touching both the RX and the RW pages, we
     * double the host TLB pressure.
     */
    last_tb = tcg_splitwx_to_rw((void *)(ret & ~TB_EXIT_MASK));
    *tb_exit = ret & TB_EXIT_MASK;

    trace_exec_tb_exit(last_tb, *tb_exit);

    if (*tb_exit > TB_EXIT_IDX1) {
        /* We didn't start executing this TB (eg because the instruction
         * counter hit zero); we must restore the guest PC to the address
         * of the start of the TB.
         */
        const CPUClass *cc = cpu->cc;
        const TCGCPUOps *tcg_ops = cc->tcg_ops;

        if (tcg_ops->synchronize_from_tb) {
            tcg_ops->synchronize_from_tb(cpu, last_tb);
        } else {
            tcg_debug_assert(!(tb_cflags(last_tb) & CF_PCREL));
            assert(cc->set_pc);
            cc->set_pc(cpu, last_tb->pc);
        }
        if (qemu_loglevel_mask(CPU_LOG_EXEC)) {
            vaddr pc = log_pc(cpu, last_tb);
            if (qemu_log_in_addr_range(pc)) {
                qemu_log("Stopped execution of TB chain before %p [%016"
                         VADDR_PRIx "] %s\n",
                         last_tb->tc.ptr, pc, lookup_symbol(pc));
            }
        }
    }

    /*
     * If gdb single-step, and we haven't raised another exception,
     * raise a debug exception.  Single-step with another exception
     * is handled in cpu_handle_exception.
     */
    if (unlikely(cpu_single_stepping(cpu)) && cpu->exception_index == -1) {
        cpu->exception_index = EXCP_DEBUG;
        cpu_loop_exit(cpu);
    }

    return last_tb;
}


static void cpu_exec_enter(CPUState *cpu)
{
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;

    if (tcg_ops->cpu_exec_enter) {
        tcg_ops->cpu_exec_enter(cpu);
    }
}

static void cpu_exec_exit(CPUState *cpu)
{
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;

    if (tcg_ops->cpu_exec_exit) {
        tcg_ops->cpu_exec_exit(cpu);
    }
}

static void cpu_exec_longjmp_cleanup(CPUState *cpu)
{
    /* Non-buggy compilers preserve this; assert the correct value. */
    g_assert(cpu == current_cpu);

#ifdef CONFIG_USER_ONLY
    clear_helper_retaddr();
    if (have_mmap_lock()) {
        mmap_unlock();
    }
#else
    /*
     * For softmmu, a tlb_fill fault during translation will land here,
     * and we need to release any page locks held.  In system mode we
     * have one tcg_ctx per thread, so we know it was this cpu doing
     * the translation.
     *
     * Alternative 1: Install a cleanup to be called via an exception
     * handling safe longjmp.  It seems plausible that all our hosts
     * support such a thing.  We'd have to properly register unwind info
     * for the JIT for EH, rather that just for GDB.
     *
     * Alternative 2: Set and restore cpu->jmp_env in tb_gen_code to
     * capture the cpu_loop_exit longjmp, perform the cleanup, and
     * jump again to arrive here.
     */
    if (tcg_ctx->gen_tb) {
        tb_unlock_pages(tcg_ctx->gen_tb);
        tcg_ctx->gen_tb = NULL;
    }
#endif
    if (bql_locked()) {
        bql_unlock();
    }
    assert_no_pages_locked();
}

#ifndef CONFIG_USER_ONLY
/* Isolated experiment: bounded static control-flow walk. Only generate TBs;
 * never call cpu_exec or execute generated code. Normal cache keys and code
 * invalidation remain in force. An indirect branch ends the explored path. */
static __thread struct {
    bool active;
    unsigned count, limit, dropped;
    uint64_t *pc;
    GHashTable *seen;
} boot_pretranslate;

bool tcg_boot_pretranslate_active(void)
{
    return boot_pretranslate.active;
}

void tcg_boot_pretranslate_hint(vaddr pc)
{
    if (!boot_pretranslate.active || (pc & 1)) { return; }
    uint64_t key = pc;
    if (g_hash_table_contains(boot_pretranslate.seen, &key)) { return; }
    if (boot_pretranslate.count < boot_pretranslate.limit) {
        uint64_t *slot = &boot_pretranslate.pc[boot_pretranslate.count++];
        *slot = pc;
        g_hash_table_add(boot_pretranslate.seen, slot);
    } else {
        boot_pretranslate.dropped++;
    }
}


void tcg_cpu_boot_pretranslate(CPUState *cpu)
{
    CPUState *previous_cpu = current_cpu;
    int previous_exception = cpu->exception_index;
    int64_t started = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    volatile unsigned generated = 0, skipped = 0;
    bool locked = bql_locked();
    TCGTBCPUState s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);
    RCU_READ_LOCK_GUARD();

    g_assert(cpu->stopped && !cpu->running);
    current_cpu = cpu;
    s.cflags = curr_cflags(cpu);
    /* Keep a strict bound even for malformed ROMs. Keys point into a fixed
     * allocation and are valid until the entire walk finishes. Only code
     * generation occurs here, before VM time starts; the limit is not a
     * guest timing or watchdog setting. Existing callers retain 4096. */
    const char *setting = getenv("TC4X_BOOT_PRETRANSLATE_LIMIT");
    uint64_t limit = 4096;
    if (setting) {
        char *end;
        uint64_t requested = g_ascii_strtoull(setting, &end, 10);
        if (*setting && !*end && requested >= 256 && requested <= 65536) {
            limit = requested;
        }
    }
    boot_pretranslate.limit = limit;
    boot_pretranslate.pc = g_new(uint64_t, limit);
    boot_pretranslate.seen = g_hash_table_new(g_int64_hash, g_int64_equal);
    boot_pretranslate.count = 0;
    boot_pretranslate.dropped = 0;
    boot_pretranslate.active = true;
    tcg_boot_pretranslate_hint(s.pc);
    if (sigsetjmp(cpu->jmp_env, 0) == 0) {
        for (unsigned i = 0; i < boot_pretranslate.count; i++) {
            s.pc = boot_pretranslate.pc[i];
            if (!cpu->cc->tcg_ops->pretranslate_safe(cpu, s.pc)) { skipped++; continue; }
            if (!tb_lookup(cpu, s)) {
                mmap_lock();
                tb_gen_code(cpu, s);
                mmap_unlock();
                generated++;
                if (getenv("TC4X_BOOT_PRE_KEYS")) {
                    fprintf(stderr, "BOOTPREKEY pc=%08" PRIx64
                            " flags=%u cflags=%u\n", (uint64_t)s.pc,
                            s.flags, s.cflags);
                }
            }
        }
    } else {
        cpu_exec_longjmp_cleanup(cpu);
        if (locked && !bql_locked()) { bql_lock(); }
    }
    boot_pretranslate.active = false;
    g_hash_table_destroy(boot_pretranslate.seen);
    g_free(boot_pretranslate.pc);
    boot_pretranslate.seen = NULL;
    boot_pretranslate.pc = NULL;
    cpu->exception_index = previous_exception;
    current_cpu = previous_cpu;
    fprintf(stderr, "BOOTPRE generated=%u queued=%u skipped=%u wall_ns=%" PRId64
            " virt_ns=%" PRId64 " state_unchanged=1\n", generated,
            boot_pretranslate.count, skipped,
            qemu_clock_get_ns(QEMU_CLOCK_HOST) - started,
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    fprintf(stderr, "BOOTPRECOVER limit=%u dropped=%u\n",
            boot_pretranslate.limit, boot_pretranslate.dropped);
}
#endif

void cpu_exec_step_atomic(CPUState *cpu)
{
    TranslationBlock *tb;
    int tb_exit;

    if (sigsetjmp(cpu->jmp_env, 0) == 0) {
        start_exclusive();
        g_assert(cpu == current_cpu);
        g_assert(!cpu->running);
        cpu->running = true;

        TCGTBCPUState s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);
        s.cflags = curr_cflags(cpu);

        /* Execute in a serial context. */
        s.cflags &= ~CF_PARALLEL;
        /* After 1 insn, return and release the exclusive lock. */
        s.cflags |= CF_NO_GOTO_TB | CF_NO_GOTO_PTR |
                    CF_NOIRQ | CF_STEP_ATOMIC | 1;

        /*
         * No need to check_for_breakpoints here.
         * We only arrive in cpu_exec_step_atomic after beginning execution
         * of an insn that includes an atomic operation we can't handle.
         * Any breakpoint for this insn will have been recognized earlier.
         */

        tb = tb_lookup(cpu, s);
        if (tb == NULL) {
            mmap_lock();
            tb = tb_gen_code(cpu, s);
            mmap_unlock();
        }

        cpu_exec_enter(cpu);
        /* execute the generated code */
        trace_exec_tb(tb, s.pc);
        cpu_tb_exec(cpu, tb, &tb_exit);
        cpu_exec_exit(cpu);
    } else {
        cpu_exec_longjmp_cleanup(cpu);
    }

    /*
     * As we start the exclusive region before codegen we must still
     * be in the region if we longjump out of either the codegen or
     * the execution.
     */
    g_assert(cpu_in_exclusive_context(cpu));
    cpu->running = false;
    end_exclusive();
}

void tb_set_jmp_target(TranslationBlock *tb, int n, uintptr_t addr)
{
    /*
     * Get the rx view of the structure, from which we find the
     * executable code address, and tb_target_set_jmp_target can
     * produce a pc-relative displacement to jmp_target_addr[n].
     */
    const TranslationBlock *c_tb = tcg_splitwx_to_rx(tb);
    uintptr_t offset = tb->jmp_insn_offset[n];
    uintptr_t jmp_rx = (uintptr_t)tb->tc.ptr + offset;
    uintptr_t jmp_rw = jmp_rx - tcg_splitwx_diff;

    tb->jmp_target_addr[n] = addr;
    tb_target_set_jmp_target(c_tb, n, jmp_rx, jmp_rw);
}

static inline void tb_add_jump(TranslationBlock *tb, int n,
                               TranslationBlock *tb_next)
{
    uintptr_t old;

    qemu_thread_jit_write();
    assert(n < ARRAY_SIZE(tb->jmp_list_next));
    qemu_spin_lock(&tb_next->jmp_lock);

    /* make sure the destination TB is valid */
    if (tb_next->cflags & CF_INVALID) {
        goto out_unlock_next;
    }
    /* Atomically claim the jump destination slot only if it was NULL */
    old = qatomic_cmpxchg(&tb->jmp_dest[n], (uintptr_t)NULL,
                          (uintptr_t)tb_next);
    if (old) {
        goto out_unlock_next;
    }

    /* patch the native jump address */
    tb_set_jmp_target(tb, n, (uintptr_t)tb_next->tc.ptr);

    /* add in TB jmp list */
    tb->jmp_list_next[n] = tb_next->jmp_list_head;
    tb_next->jmp_list_head = (uintptr_t)tb | n;

    qemu_spin_unlock(&tb_next->jmp_lock);

    qemu_log_mask(CPU_LOG_EXEC, "Linking TBs %p index %d -> %p\n",
                  tb->tc.ptr, n, tb_next->tc.ptr);
    return;

 out_unlock_next:
    qemu_spin_unlock(&tb_next->jmp_lock);
}

#ifndef CONFIG_USER_ONLY
static bool cpu_poll_while_halted(CPUState *cpu)
{
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;

    if (tcg_ops->poll_during_halt) {
        tcg_ops->poll_during_halt(cpu);
    }

    if (!cpu_has_work(cpu)) {
        return false;
    }

    if (tcg_ops->leaving_halt) {
        tcg_ops->leaving_halt(cpu);
    }

    cpu->halted = 0; /* allow execution */

    return true;
}
#endif /* !CONFIG_USER_ONLY */

static inline void cpu_handle_debug_exception(CPUState *cpu)
{
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
    CPUWatchpoint *wp;

    if (!cpu->watchpoint_hit) {
        QTAILQ_FOREACH(wp, &cpu->watchpoints, entry) {
            wp->flags &= ~BP_WATCHPOINT_HIT;
        }
    }

    if (tcg_ops->debug_excp_handler) {
        tcg_ops->debug_excp_handler(cpu);
    }
}

static inline bool cpu_handle_exception(CPUState *cpu, int *excp)
{
    if (cpu->exception_index < 0) {
#ifndef CONFIG_USER_ONLY
        if (replay_has_exception()
            && cpu->neg.icount_decr.u16.low + cpu->icount_extra == 0) {
            /* Execute just one insn to trigger exception pending in the log */
            cpu->cflags_next_tb = (curr_cflags(cpu) & ~CF_USE_ICOUNT)
                | CF_NOIRQ | 1;
        }
#endif
        return false;
    }

    if (cpu->exception_index >= EXCP_INTERRUPT) {
        /* exit request from the cpu execution loop */
        *excp = cpu->exception_index;
        if (*excp == EXCP_DEBUG) {
            cpu_handle_debug_exception(cpu);
        }
        cpu->exception_index = -1;
        return true;
    }

#if defined(CONFIG_USER_ONLY)
    /*
     * If user mode only, we simulate a fake exception which will be
     * handled outside the cpu execution loop.
     */
    const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
    if (tcg_ops->fake_user_interrupt) {
        tcg_ops->fake_user_interrupt(cpu);
    }
    *excp = cpu->exception_index;
    cpu->exception_index = -1;
    return true;
#else
    if (replay_exception()) {
        const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;

        bql_lock();
        tcg_ops->do_interrupt(cpu);
        bql_unlock();
        cpu->exception_index = -1;

        if (unlikely(cpu_single_stepping(cpu))) {
            /*
             * After processing the exception, ensure an EXCP_DEBUG is
             * raised when single-stepping so that GDB doesn't miss the
             * next instruction.
             */
            *excp = EXCP_DEBUG;
            cpu_handle_debug_exception(cpu);
            return true;
        }
    } else if (!replay_has_interrupt()) {
        /* give a chance to iothread in replay mode */
        *excp = EXCP_INTERRUPT;
        return true;
    }
#endif

    return false;
}

void tcg_kick_vcpu_thread(CPUState *cpu)
{
    /*
     * Ensure cpu_exec will see the reason why the exit request was set.
     * FIXME: this is not always needed.  Other accelerators instead
     * read interrupt_request and set exit_request on demand from the
     * CPU thread; see kvm_arch_pre_run() for example.
     */
    qatomic_store_release(&cpu->exit_request, true);

    /* Ensure cpu_exec will see the exit request after TCG has exited.  */
    qatomic_store_release(&cpu->neg.icount_decr.u16.high, -1);
}

static inline bool icount_exit_request(CPUState *cpu)
{
    if (!icount_enabled()) {
        return false;
    }
    if (cpu->cflags_next_tb != -1 && !(cpu->cflags_next_tb & CF_USE_ICOUNT)) {
        return false;
    }
    return cpu->neg.icount_decr.u16.low + cpu->icount_extra == 0;
}

static inline bool cpu_handle_interrupt(CPUState *cpu,
                                        TranslationBlock **last_tb)
{
    /*
     * If we have requested custom cflags with CF_NOIRQ we should
     * skip checking here. Any pending interrupts will get picked up
     * by the next TB we execute under normal cflags.
     */
    if (cpu->cflags_next_tb != -1 && cpu->cflags_next_tb & CF_NOIRQ) {
        return false;
    }

    /* Clear the interrupt flag now since we're processing
     * cpu->interrupt_request and cpu->exit_request.
     * Ensure zeroing happens before reading cpu->exit_request or
     * cpu->interrupt_request (see also store-release in
     * tcg_kick_vcpu_thread())
     */
    qatomic_set_mb(&cpu->neg.icount_decr.u16.high, 0);

#ifdef CONFIG_USER_ONLY
    assert(!cpu_test_interrupt(cpu, ~0));
#else
    if (unlikely(cpu_test_interrupt(cpu, ~0)) &&
        (!cpu->cc->tcg_ops->cpu_exec_interrupt_ready ||
         cpu->cc->tcg_ops->cpu_exec_interrupt_ready(
             cpu, qatomic_read(&cpu->interrupt_request)))) {
        bql_lock();
        if (cpu_test_interrupt(cpu, CPU_INTERRUPT_DEBUG)) {
            cpu_reset_interrupt(cpu, CPU_INTERRUPT_DEBUG);
            cpu->exception_index = EXCP_DEBUG;
            bql_unlock();
            return true;
        }
        if (replay_mode == REPLAY_MODE_PLAY && !replay_has_interrupt()) {
            /* Do nothing */
        } else if (cpu_test_interrupt(cpu, CPU_INTERRUPT_HALT)) {
            replay_interrupt();
            cpu_reset_interrupt(cpu, CPU_INTERRUPT_HALT);
            cpu->halted = 1;
            cpu->exception_index = EXCP_HLT;
            bql_unlock();
            return true;
        } else {
            const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
            int interrupt_request = cpu->interrupt_request;

            if (cpu_test_interrupt(cpu, CPU_INTERRUPT_RESET)) {
                replay_interrupt();
                tcg_ops->cpu_exec_reset(cpu);
                bql_unlock();
                return true;
            }

            if (unlikely(cpu->singlestep_flags & SSTEP_NOIRQ)) {
                /* Mask out external interrupts for this step. */
                interrupt_request &= ~CPU_INTERRUPT_SSTEP_MASK;
            }

            /*
             * The target hook has 3 exit conditions:
             * False when the interrupt isn't processed,
             * True when it is, and we should restart on a new TB,
             * and via longjmp via cpu_loop_exit.
             */
            if (tcg_ops->cpu_exec_interrupt(cpu, interrupt_request)) {
                if (!tcg_ops->need_replay_interrupt ||
                    tcg_ops->need_replay_interrupt(interrupt_request)) {
                    replay_interrupt();
                }
                /*
                 * After processing the interrupt, ensure an EXCP_DEBUG is
                 * raised when single-stepping so that GDB doesn't miss the
                 * next instruction.
                 */
                if (unlikely(cpu_single_stepping(cpu))) {
                    cpu->exception_index = EXCP_DEBUG;
                    bql_unlock();
                    return true;
                }
                cpu->exception_index = -1;
                *last_tb = NULL;
            }
        }
        if (cpu_test_interrupt(cpu, CPU_INTERRUPT_EXITTB)) {
            cpu_reset_interrupt(cpu, CPU_INTERRUPT_EXITTB);
            /* ensure that no TB jump will be modified as
               the program flow was changed */
            *last_tb = NULL;
        }

        /* If we exit via cpu_loop_exit/longjmp it is reset in cpu_exec */
        bql_unlock();
    }
#endif /* !CONFIG_USER_ONLY */

    /*
     * Finally, check if we need to exit to the main loop.
     * The corresponding store-release is in cpu_exit.
     */
    if (unlikely(qatomic_load_acquire(&cpu->exit_request)) || icount_exit_request(cpu)) {
        if (cpu->exception_index == -1) {
            cpu->exception_index = EXCP_INTERRUPT;
        }
        return true;
    }

    return false;
}

static inline void cpu_loop_exec_tb(CPUState *cpu, TranslationBlock *tb,
                                    vaddr pc, TranslationBlock **last_tb,
                                    int *tb_exit)
{
    trace_exec_tb(tb, pc);
    tb = cpu_tb_exec(cpu, tb, tb_exit);
    if (*tb_exit != TB_EXIT_REQUESTED) {
        *last_tb = tb;
        return;
    }

    *last_tb = NULL;
    if (cpu_loop_exit_requested(cpu)) {
        /* Something asked us to stop executing chained TBs; just
         * continue round the main loop. Whatever requested the exit
         * will also have set something else (eg exit_request or
         * interrupt_request) which will be handled by
         * cpu_handle_interrupt.  cpu_handle_interrupt will also
         * clear cpu->icount_decr.u16.high.
         */
        return;
    }

    /* Instruction counter expired.  */
    assert(icount_enabled());
#ifndef CONFIG_USER_ONLY
    /* Ensure global icount has gone forward */
    icount_update(cpu);
    /* Refill decrementer and continue execution.  */
    int32_t insns_left = MIN(0xffff, cpu->icount_budget);
    cpu->neg.icount_decr.u16.low = insns_left;
    cpu->icount_extra = cpu->icount_budget - insns_left;

    /*
     * If the next tb has more instructions than we have left to
     * execute we need to ensure we find/generate a TB with exactly
     * insns_left instructions in it.
     */
    if (insns_left > 0 && insns_left < tb->icount)  {
        assert(insns_left <= CF_COUNT_MASK);
        assert(cpu->icount_extra == 0);
        cpu->cflags_next_tb = (tb->cflags & ~CF_COUNT_MASK) | insns_left;
    }
#endif
}

/* main execution loop */

static int __attribute__((noinline))
cpu_exec_loop(CPUState *cpu, SyncClocks *sc)
{
#ifndef CONFIG_USER_ONLY
    const bool timeline_pc_sample = tc4x_timeline_pc_sample_enabled();
    const bool timeline_mmio_context = tc4x_timeline_mmio_context_enabled;
#else
    const bool timeline_pc_sample = false, timeline_mmio_context = false;
#endif
    int excp;

    /* if an exception is pending, we execute it here */
    while (!cpu_handle_exception(cpu, &excp)) {
        TranslationBlock *last_tb = NULL;
        int tb_exit = 0;

        while (!cpu_handle_interrupt(cpu, &last_tb)) {
            TranslationBlock *tb;
            bool tb_translated;
            TCGTBCPUState s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);
            s.cflags = cpu->cflags_next_tb;

            /*
             * When requested, use an exact setting for cflags for the next
             * execution.  This is used for icount, precise smc, and stop-
             * after-access watchpoints.  Since this request should never
             * have CF_INVALID set, -1 is a convenient invalid value that
             * does not require tcg headers for cpu_common_reset.
             */
            if (s.cflags == -1) {
                s.cflags = curr_cflags(cpu);
            } else {
                cpu->cflags_next_tb = -1;
            }

            if (unlikely(timeline_pc_sample)) {
                tc4x_timeline_sample_cpu(cpu, s.pc);
            }

            if (check_for_breakpoints(cpu, s.pc, &s.cflags)) {
                break;
            }

            tb = tb_lookup(cpu, s);
            tb_translated = tb == NULL;
            if (tb == NULL) {
                CPUJumpCache *jc;
                uint32_t h;

                if (unlikely(timeline_mmio_context)) {
                    tc4x_timeline_mmio_translation_start(cpu);
                }
                mmap_lock();
                boot_tb_event(cpu, 3, s.pc);
                tb = tb_gen_code(cpu, s);
                boot_tb_event(cpu, 4, s.pc);
                mmap_unlock();
                if (unlikely(timeline_mmio_context)) {
                    tc4x_timeline_mmio_translation_done(cpu);
                }

                /*
                 * We add the TB in the virtual pc hash table
                 * for the fast lookup
                 */
                h = tb_jmp_cache_hash_func(s.pc);
                jc = cpu->tb_jmp_cache;
                tb_jmp_cache_insert(jc, h, s.pc, tb);
            }

#ifndef CONFIG_USER_ONLY
            /*
             * We don't take care of direct jumps when address mapping
             * changes in system emulation.  So it's not safe to make a
             * direct jump to a TB spanning two pages because the mapping
             * for the second page can change.
             */
            if (tb_page_addr1(tb) != -1) {
                last_tb = NULL;
            }
#endif
            /* See if we can patch the calling TB. */
            if (last_tb) {
                tb_add_jump(last_tb, tb_exit, tb);
            }

            if (unlikely(timeline_mmio_context)) {
                tc4x_timeline_mmio_note_tb(cpu, s.pc, tb->icount,
                                           tb_translated);
            }
            cpu_loop_exec_tb(cpu, tb, s.pc, &last_tb, &tb_exit);

            /* Try to align the host and virtual clocks
               if the guest is in advance */
            align_clocks(sc, cpu);
        }
    }
    return excp;
}

static int cpu_exec_setjmp(CPUState *cpu, SyncClocks *sc)
{
    /* Prepare setjmp context for exception handling. */
    if (unlikely(sigsetjmp(cpu->jmp_env, 0) != 0)) {
        cpu_exec_longjmp_cleanup(cpu);
    }

    return cpu_exec_loop(cpu, sc);
}

int cpu_exec(CPUState *cpu)
{
    int excp;
    SyncClocks sc = { 0 };

#if defined(__linux__) && !defined(CONFIG_USER_ONLY)
    if (unlikely(boot_tb_trace_enabled)) {
        boot_tb_event(cpu, 1, cpu->cc->get_pc(cpu));
    }
#endif
    /* replay_interrupt may need current_cpu */
    current_cpu = cpu;

#ifndef CONFIG_USER_ONLY
    if (cpu->halted) {
        if (!cpu_poll_while_halted(cpu)) {
            return EXCP_HALTED;
        }
        assert(!cpu->halted);
    }
#endif

    RCU_READ_LOCK_GUARD();
    cpu_exec_enter(cpu);

    /*
     * Calculate difference between guest clock and host clock.
     * This delay includes the delay of the last cycle, so
     * what we have to do is sleep until it is 0. As for the
     * advance/delay we gain here, we try to fix it next time.
     */
#if defined(__linux__) && !defined(CONFIG_USER_ONLY)
    if (unlikely(boot_tb_trace_enabled)) {
        boot_tb_event(cpu, 2, cpu->cc->get_pc(cpu));
    }
#endif
    init_delay_params(&sc, cpu);

    excp = cpu_exec_setjmp(cpu, &sc);

    cpu_exec_exit(cpu);
    return excp;
}

bool tcg_exec_realizefn(CPUState *cpu, Error **errp)
{
    static bool tcg_target_initialized;

    if (!tcg_target_initialized) {
        diagnostic_cache_count = getenv("TC4X_TB_CACHE_STATS") != NULL;
        if (diagnostic_cache_count) { atexit(diagnostic_cache_dump); }
        /* Check mandatory TCGCPUOps handlers */
        const TCGCPUOps *tcg_ops = cpu->cc->tcg_ops;
#ifndef CONFIG_USER_ONLY
        assert(tcg_ops->cpu_exec_interrupt);
        assert(tcg_ops->cpu_exec_reset);
        assert(tcg_ops->pointer_wrap);
#endif /* !CONFIG_USER_ONLY */
        assert(tcg_ops->translate_code);
        assert(tcg_ops->get_tb_cpu_state);
        assert(tcg_ops->mmu_index);
        tcg_ops->initialize();
        tcg_target_initialized = true;
    }

    /* Pick up one-insn-per-tb and -d nochain from the command line. */
    tcg_update_cflags(cpu);

    cpu->tb_jmp_cache = g_new0(CPUJumpCache, 1);
    tlb_init(cpu);
#ifndef CONFIG_USER_ONLY
    tcg_iommu_init_notifier_list(cpu);
#endif /* !CONFIG_USER_ONLY */
    /* qemu_plugin_vcpu_init_hook delayed until cpu_index assigned. */

    return true;
}

/* undo the initializations in reverse order */
void tcg_exec_unrealizefn(CPUState *cpu)
{
#ifndef CONFIG_USER_ONLY
    tcg_iommu_free_notifier_list(cpu);
#endif /* !CONFIG_USER_ONLY */

    tlb_destroy(cpu);
    g_free_rcu(cpu->tb_jmp_cache, rcu);
}
