/*
 *  Host code generation
 *
 *  Copyright (c) 2003 Fabrice Bellard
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
#include "qemu/trace-clock.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"

#include "trace.h"
#include "disas/disas.h"
#include "tcg/tcg.h"
#include "exec/mmap-lock.h"
#include "tb-internal.h"
#include "exec/tb-flush.h"
#include "qemu/cacheinfo.h"
#include "qemu/target-info.h"
#include "exec/log.h"
#include "exec/icount.h"
#include "accel/tcg/cpu-loop.h"
#include "accel/tcg/cpu-ops.h"
#include "tb-jmp-cache.h"
#include "tb-hash.h"
#include "tb-context.h"
#include "internal-common.h"
#include "tcg/perf.h"
#include "tcg/insn-start-words.h"

TBContext tb_ctx;

static unsigned tb_max_insns_limit;

static void __attribute__((constructor)) tb_max_insns_init(void)
{
    const char *setting = getenv("TC4X_TB_MAX_INSNS");

    if (setting) {
        tb_max_insns_limit =
            MIN(TCG_MAX_INSNS,
                MAX(1, g_ascii_strtoull(setting, NULL, 0)));
    }
}

/*
 * Encode VAL as a signed leb128 sequence at P.
 * Return P incremented past the encoded value.
 */
static uint8_t *encode_sleb128(uint8_t *p, int64_t val)
{
    int more, byte;

    do {
        byte = val & 0x7f;
        val >>= 7;
        more = !((val == 0 && (byte & 0x40) == 0)
                 || (val == -1 && (byte & 0x40) != 0));
        if (more) {
            byte |= 0x80;
        }
        *p++ = byte;
    } while (more);

    return p;
}

/*
 * Decode a signed leb128 sequence at *PP; increment *PP past the
 * decoded value.  Return the decoded value.
 */
static int64_t decode_sleb128(const uint8_t **pp)
{
    const uint8_t *p = *pp;
    int64_t val = 0;
    int byte, shift = 0;

    do {
        byte = *p++;
        val |= (int64_t)(byte & 0x7f) << shift;
        shift += 7;
    } while (byte & 0x80);
    if (shift < 64 && (byte & 0x40)) {
        val |= -(int64_t)1 << shift;
    }

    *pp = p;
    return val;
}

/* Encode the data collected about the instructions while compiling TB.
   Place the data at BLOCK, and return the number of bytes consumed.

   The logical table consists of INSN_START_WORDS uint64_t's,
   which come from the target's insn_start data, followed by a uintptr_t
   which comes from the host pc of the end of the code implementing the insn.

   Each line of the table is encoded as sleb128 deltas from the previous
   line.  The seed for the first line is { tb->pc, 0..., tb->tc.ptr }.
   That is, the first column is seeded with the guest pc, the last column
   with the host pc, and the middle columns with zeros.  */

static int encode_search(TranslationBlock *tb, uint8_t *block)
{
    uint8_t *highwater = tcg_ctx->code_gen_highwater;
    uint64_t *insn_data = tcg_ctx->gen_insn_data;
    uint16_t *insn_end_off = tcg_ctx->gen_insn_end_off;
    uint8_t *p = block;
    int i, j, n;

    for (i = 0, n = tb->icount; i < n; ++i) {
        uint64_t prev, curr;

        for (j = 0; j < INSN_START_WORDS; ++j) {
            if (i == 0) {
                prev = (!(tb_cflags(tb) & CF_PCREL) && j == 0 ? tb->pc : 0);
            } else {
                prev = insn_data[(i - 1) * INSN_START_WORDS + j];
            }
            curr = insn_data[i * INSN_START_WORDS + j];
            p = encode_sleb128(p, curr - prev);
        }
        prev = (i == 0 ? 0 : insn_end_off[i - 1]);
        curr = insn_end_off[i];
        p = encode_sleb128(p, curr - prev);

        /* Test for (pending) buffer overflow.  The assumption is that any
           one row beginning below the high water mark cannot overrun
           the buffer completely.  Thus we can test for overflow after
           encoding a row without having to check during encoding.  */
        if (unlikely(p > highwater)) {
            return -1;
        }
    }

    return p - block;
}

static int cpu_unwind_data_from_tb(TranslationBlock *tb, uintptr_t host_pc,
                                   uint64_t *data)
{
    uintptr_t iter_pc = (uintptr_t)tb->tc.ptr;
    const uint8_t *p = tb->tc.ptr + tb->tc.size;
    int i, j, num_insns = tb->icount;

    host_pc -= GETPC_ADJ;

    if (host_pc < iter_pc) {
        return -1;
    }

    memset(data, 0, sizeof(uint64_t) * INSN_START_WORDS);
    if (!(tb_cflags(tb) & CF_PCREL)) {
        data[0] = tb->pc;
    }

    /*
     * Reconstruct the stored insn data while looking for the point
     * at which the end of the insn exceeds host_pc.
     */
    for (i = 0; i < num_insns; ++i) {
        for (j = 0; j < INSN_START_WORDS; ++j) {
            data[j] += decode_sleb128(&p);
        }
        iter_pc += decode_sleb128(&p);
        if (iter_pc > host_pc) {
            return num_insns - i;
        }
    }
    return -1;
}

/*
 * The cpu state corresponding to 'host_pc' is restored in
 * preparation for exiting the TB.
 */
void cpu_restore_state_from_tb(CPUState *cpu, TranslationBlock *tb,
                               uintptr_t host_pc)
{
    uint64_t data[INSN_START_WORDS];
    int insns_left = cpu_unwind_data_from_tb(tb, host_pc, data);

    if (insns_left < 0) {
        return;
    }

    if (tb_cflags(tb) & CF_USE_ICOUNT) {
        assert(icount_enabled());
        /*
         * Reset the cycle counter to the start of the block and
         * shift if to the number of actually executed instructions.
         */
        cpu->neg.icount_decr.u16.low += insns_left;
    }

    cpu->cc->tcg_ops->restore_state_to_opc(cpu, tb, data);
}

bool cpu_restore_state(CPUState *cpu, uintptr_t host_pc)
{
    /*
     * The host_pc has to be in the rx region of the code buffer.
     * If it is not we will not be able to resolve it here.
     * The two cases where host_pc will not be correct are:
     *
     *  - fault during translation (instruction fetch)
     *  - fault from helper (not using GETPC() macro)
     *
     * Either way we need return early as we can't resolve it here.
     */
    if (in_code_gen_buffer((const void *)(host_pc - tcg_splitwx_diff))) {
        TranslationBlock *tb = tcg_tb_lookup(host_pc);
        if (tb) {
            cpu_restore_state_from_tb(cpu, tb, host_pc);
            return true;
        }
    }
    return false;
}

bool cpu_unwind_state_data(CPUState *cpu, uintptr_t host_pc, uint64_t *data)
{
    if (in_code_gen_buffer((const void *)(host_pc - tcg_splitwx_diff))) {
        TranslationBlock *tb = tcg_tb_lookup(host_pc);
        if (tb) {
            return cpu_unwind_data_from_tb(tb, host_pc, data) >= 0;
        }
    }
    return false;
}

void page_init(void)
{
    page_table_config_init();
}

/*
 * Isolate the portion of code gen which can setjmp/longjmp.
 * Return the size of the generated code, or negative on error.
 */
static int setjmp_gen_code(CPUArchState *env, TranslationBlock *tb,
                           vaddr pc, void *host_pc,
                           int *max_insns, int64_t *ti)
{
    int ret = sigsetjmp(tcg_ctx->jmp_trans, 0);
    if (unlikely(ret != 0)) {
        return ret;
    }

    tcg_func_start(tcg_ctx);

    CPUState *cs = env_cpu(env);
    tcg_ctx->cpu = cs;
    cs->cc->tcg_ops->translate_code(cs, tb, max_insns, pc, host_pc);

    assert(tb->size != 0);
    tcg_ctx->cpu = NULL;
    *max_insns = tb->icount;

    return tcg_gen_code(tcg_ctx, tb, pc);
}

/* Default-off, bounded diagnostic. No generated instructions or guest state
 * changes. Per-vCPU rows, dumped only after QEMU has stopped its threads. */
static bool late_tb_enabled;
static int64_t late_tb_after = 40000000000LL;
#define LATE_TB_CORES 6
#define LATE_TB_SECONDS 30
#define LATE_TB_ROWS 4096
typedef struct LateTbTicket {
    int slot;
    int64_t virt, host, thread;
} LateTbTicket;
static struct {
    uint64_t begun, done, io, ns, wall, insns, bytes;
} late_tb_stats[LATE_TB_CORES][LATE_TB_SECONDS];
static struct {
    uint64_t pc, phys;
    int64_t virt, ns, wall;
    uint32_t flags, cflags, insns, bytes, kind;
} late_tb_rows[LATE_TB_CORES][LATE_TB_ROWS];
static unsigned late_tb_count[LATE_TB_CORES];


static int late_tb_slot(CPUState *cpu, int64_t *virt)
{
    if (!late_tb_enabled || icount_enabled() || cpu->cpu_index < 0 ||
        cpu->cpu_index >= LATE_TB_CORES) {
        return -1;
    }
    *virt = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (*virt < late_tb_after || *virt >= late_tb_after + 30000000000LL) {
        return -1;
    }
    return (*virt - late_tb_after) / 1000000000;
}

static void late_tb_dump(void)
{
    for (unsigned c = 0; c < LATE_TB_CORES; c++) {
        for (unsigned i = 0; i < LATE_TB_SECONDS; i++) {
            fprintf(stderr, "LATETBS cpu=%u sec=%u begun=%"PRIu64
                    " done=%"PRIu64" io=%"PRIu64" ns=%"PRIu64
                    " wall=%"PRIu64" insns=%"PRIu64" bytes=%"PRIu64"\n",
                    c, i + (unsigned)(late_tb_after / 1000000000), late_tb_stats[c][i].begun,
                    late_tb_stats[c][i].done, late_tb_stats[c][i].io,
                    late_tb_stats[c][i].ns, late_tb_stats[c][i].wall,
                    late_tb_stats[c][i].insns, late_tb_stats[c][i].bytes);
        }
        for (unsigned i = 0; i < late_tb_count[c]; i++) {
            fprintf(stderr, "LATETBR cpu=%u i=%u pc=%08"PRIx64
                    " phys=%"PRIx64" virt=%"PRId64" ns=%"PRId64
                    " wall=%"PRId64" flags=%u cflags=%u insns=%u bytes=%u kind=%u\n",
                    c, i, late_tb_rows[c][i].pc, late_tb_rows[c][i].phys,
                    late_tb_rows[c][i].virt, late_tb_rows[c][i].ns,
                    late_tb_rows[c][i].wall, late_tb_rows[c][i].flags,
                    late_tb_rows[c][i].cflags, late_tb_rows[c][i].insns,
                    late_tb_rows[c][i].bytes, late_tb_rows[c][i].kind);
        }
    }
}

static void __attribute__((constructor)) late_tb_init(void)
{
    late_tb_enabled = getenv("TC4X_LATE_TB_TRACE") != NULL;
    const char *after = getenv("TC4X_LATE_TB_AFTER_NS");
    if (after) {
        late_tb_after = g_ascii_strtoll(after, NULL, 0);
        assert(late_tb_after >= 0 && late_tb_after <= 600000000000LL);
    }
    if (late_tb_enabled) {
        atexit(late_tb_dump);
    }
}

static LateTbTicket late_tb_begin(CPUState *cpu)
{
    LateTbTicket t = { .slot = -1 };
    t.slot = late_tb_slot(cpu, &t.virt);
    if (t.slot >= 0) {
        late_tb_stats[cpu->cpu_index][t.slot].begun++;
        t.host = trace_monotonic_ns();
        t.thread = trace_thread_cpu_ns();
    }
    return t;
}

static void late_tb_end(CPUState *cpu, TCGTBCPUState s,
                        TranslationBlock *tb, LateTbTicket t, unsigned kind)
{
    if (t.slot >= 0) {
        unsigned c = cpu->cpu_index, n = late_tb_count[c];
        int64_t ns = trace_thread_cpu_ns() - t.thread;
        int64_t wall = trace_monotonic_ns() - t.host;
        late_tb_stats[c][t.slot].done++;
        late_tb_stats[c][t.slot].ns += ns;
        late_tb_stats[c][t.slot].wall += wall;
        late_tb_stats[c][t.slot].insns += tb->icount;
        late_tb_stats[c][t.slot].bytes += tb->tc.size;
        if (n < LATE_TB_ROWS) {
            late_tb_count[c]++;
            late_tb_rows[c][n].pc = s.pc;
            late_tb_rows[c][n].phys = tb_page_addr0(tb);
            late_tb_rows[c][n].virt = t.virt;
            late_tb_rows[c][n].ns = ns;
            late_tb_rows[c][n].wall = wall;
            late_tb_rows[c][n].flags = s.flags;
            late_tb_rows[c][n].cflags = s.cflags;
            late_tb_rows[c][n].insns = tb->icount;
            late_tb_rows[c][n].bytes = tb->tc.size;
            late_tb_rows[c][n].kind = kind;
        }
    }
}

#ifndef CONFIG_USER_ONLY
static void late_tb_io(CPUState *cpu, TranslationBlock *tb)
{
    int64_t virt;
    int slot = late_tb_slot(cpu, &virt);
    if (slot >= 0) {
        unsigned c = cpu->cpu_index, n = late_tb_count[c];
        late_tb_stats[c][slot].io++;
        if (n < LATE_TB_ROWS) {
            late_tb_count[c]++;
            late_tb_rows[c][n].pc = cpu->cc->get_pc(cpu);
            /* kind=3: phys field deliberately records discarded TB start PC. */
            late_tb_rows[c][n].phys = tb->pc;
            late_tb_rows[c][n].virt = virt;
            late_tb_rows[c][n].flags = tb->flags;
            late_tb_rows[c][n].cflags = tb->cflags;
            late_tb_rows[c][n].kind = 3;
        }
    }
}
#endif

/* Called with mmap_lock held for user mode emulation.  */
TranslationBlock *tb_gen_code(CPUState *cpu, TCGTBCPUState s)
{
    CPUArchState *env = cpu_env(cpu);
    TranslationBlock *tb, *existing_tb;
    tb_page_addr_t phys_pc, phys_p2;
    tcg_insn_unit *gen_code_buf;
    int gen_code_size, search_size, max_insns;
    int64_t ti;
    void *host_pc;
    LateTbTicket late_ticket = late_tb_begin(cpu);

    assert_memory_lock();
    qemu_thread_jit_write();

    phys_pc = get_page_addr_code_hostp(env, s.pc, &host_pc);

    if (phys_pc == -1) {
        /* Generate a one-shot TB with 1 insn in it */
        s.cflags = (s.cflags & ~CF_COUNT_MASK) | 1;
    }

    max_insns = s.cflags & CF_COUNT_MASK;
    if (max_insns == 0) {
        max_insns = TCG_MAX_INSNS;
    }
    if (tb_max_insns_limit) {
        max_insns = MIN(max_insns, tb_max_insns_limit);
    }
    QEMU_BUILD_BUG_ON(CF_COUNT_MASK + 1 != TCG_MAX_INSNS);

 buffer_overflow:
    assert_no_pages_locked();
    tb = tcg_tb_alloc(tcg_ctx);
    if (unlikely(!tb)) {
        /* flush must be done */
        if (cpu_in_serial_context(cpu)) {
            trace_tb_gen_code_buffer_overflow("tcg_tb_alloc");
            tb_flush__exclusive_or_serial();
            goto buffer_overflow;
        }
        queue_tb_flush(cpu);
        mmap_unlock();
        /* Make the execution loop process the flush as soon as possible.  */
        cpu->exception_index = EXCP_INTERRUPT;
        cpu_loop_exit(cpu);
    }

    gen_code_buf = tcg_ctx->code_gen_ptr;
    tb->tc.ptr = tcg_splitwx_to_rx(gen_code_buf);
    if (!(s.cflags & CF_PCREL)) {
        tb->pc = s.pc;
    }
    tb->cs_base = s.cs_base;
    tb->flags = s.flags;
    tb->cflags = s.cflags;
    tb_set_page_addr0(tb, phys_pc);
    tb_set_page_addr1(tb, -1);
    if (phys_pc != -1) {
        tb_lock_page0(phys_pc);
    }

    tcg_ctx->gen_tb = tb;
    tcg_ctx->guest_mo = cpu->cc->tcg_ops->guest_default_memory_order;

 restart_translate:
    trace_translate_block(tb, s.pc, tb->tc.ptr);

    gen_code_size = setjmp_gen_code(env, tb, s.pc, host_pc, &max_insns, &ti);
    if (unlikely(gen_code_size < 0)) {
        switch (gen_code_size) {
        case -1:
            trace_tb_gen_code_buffer_overflow("setjmp_gen_code");
            /*
             * Overflow of code_gen_buffer, or the current slice of it.
             *
             * TODO: We don't need to re-do tcg_ops->translate_code, nor
             * should we re-do the tcg optimization currently hidden
             * inside tcg_gen_code.  All that should be required is to
             * flush the TBs, allocate a new TB, re-initialize it per
             * above, and re-do the actual code generation.
             */
            qemu_log_mask(CPU_LOG_TB_OP | CPU_LOG_TB_OP_OPT,
                          "Restarting code generation for "
                          "code_gen_buffer overflow\n");
            tb_unlock_pages(tb);
            tcg_ctx->gen_tb = NULL;
            goto buffer_overflow;

        case -2:
            /*
             * The code generated for the TranslationBlock is too large.
             * The maximum size allowed by the unwind info is 64k.
             * There may be stricter constraints from relocations
             * in the tcg backend.
             *
             * Try again with half as many insns as we attempted this time.
             * If a single insn overflows, there's a bug somewhere...
             */
            assert(max_insns > 1);
            max_insns /= 2;
            qemu_log_mask(CPU_LOG_TB_OP | CPU_LOG_TB_OP_OPT,
                          "Restarting code generation with "
                          "smaller translation block (max %d insns)\n",
                          max_insns);

            /*
             * The half-sized TB may not cross pages.
             * TODO: Fix all targets that cross pages except with
             * the first insn, at which point this can't be reached.
             */
            phys_p2 = tb_page_addr1(tb);
            if (unlikely(phys_p2 != -1)) {
                tb_unlock_page1(phys_pc, phys_p2);
                tb_set_page_addr1(tb, -1);
            }
            goto restart_translate;

        case -3:
            /*
             * We had a page lock ordering problem.  In order to avoid
             * deadlock we had to drop the lock on page0, which means
             * that everything we translated so far is compromised.
             * Restart with locks held on both pages.
             */
            qemu_log_mask(CPU_LOG_TB_OP | CPU_LOG_TB_OP_OPT,
                          "Restarting code generation with re-locked pages");
            goto restart_translate;

        default:
            g_assert_not_reached();
        }
    }
    tcg_ctx->gen_tb = NULL;

    search_size = encode_search(tb, (void *)gen_code_buf + gen_code_size);
    if (unlikely(search_size < 0)) {
        trace_tb_gen_code_buffer_overflow("encode_search");
        tb_unlock_pages(tb);
        goto buffer_overflow;
    }
    tb->tc.size = gen_code_size;

    /*
     * For CF_PCREL, attribute all executions of the generated code
     * to its first mapping.
     */
    perf_report_code(s.pc, tb, tcg_splitwx_to_rx(gen_code_buf));

    if (qemu_loglevel_mask(CPU_LOG_TB_OUT_ASM) &&
        qemu_log_in_addr_range(s.pc)) {
        FILE *logfile = qemu_log_trylock();
        if (logfile) {
            int code_size, data_size;
            const tcg_target_ulong *rx_data_gen_ptr;
            size_t chunk_start;
            int insn = 0;

            if (tcg_ctx->data_gen_ptr) {
                rx_data_gen_ptr = tcg_splitwx_to_rx(tcg_ctx->data_gen_ptr);
                code_size = (const void *)rx_data_gen_ptr - tb->tc.ptr;
                data_size = gen_code_size - code_size;
            } else {
                rx_data_gen_ptr = 0;
                code_size = gen_code_size;
                data_size = 0;
            }

            /* Dump header and the first instruction */
            fprintf(logfile, "OUT: [size=%d]\n", gen_code_size);
            fprintf(logfile,
                    "  -- guest addr 0x%016" PRIx64 " + tb prologue\n",
                    tcg_ctx->gen_insn_data[insn * INSN_START_WORDS]);
            chunk_start = tcg_ctx->gen_insn_end_off[insn];
            disas(logfile, tb->tc.ptr, chunk_start);

            /*
             * Dump each instruction chunk, wrapping up empty chunks into
             * the next instruction. The whole array is offset so the
             * first entry is the beginning of the 2nd instruction.
             */
            while (insn < tb->icount) {
                size_t chunk_end = tcg_ctx->gen_insn_end_off[insn];
                if (chunk_end > chunk_start) {
                    fprintf(logfile, "  -- guest addr 0x%016" PRIx64 "\n",
                            tcg_ctx->gen_insn_data[insn * INSN_START_WORDS]);
                    disas(logfile, tb->tc.ptr + chunk_start,
                          chunk_end - chunk_start);
                    chunk_start = chunk_end;
                }
                insn++;
            }

            if (chunk_start < code_size) {
                fprintf(logfile, "  -- tb slow paths + alignment\n");
                disas(logfile, tb->tc.ptr + chunk_start,
                      code_size - chunk_start);
            }

            /* Finally dump any data we may have after the block */
            if (data_size) {
                int i;
                fprintf(logfile, "  data: [size=%d]\n", data_size);
                for (i = 0; i < data_size / sizeof(tcg_target_ulong); i++) {
                    if (sizeof(tcg_target_ulong) == 8) {
                        fprintf(logfile,
                                "0x%08" PRIxPTR ":  .quad  0x%016" TCG_PRIlx "\n",
                                (uintptr_t)&rx_data_gen_ptr[i], rx_data_gen_ptr[i]);
                    } else if (sizeof(tcg_target_ulong) == 4) {
                        fprintf(logfile,
                                "0x%08" PRIxPTR ":  .long  0x%08" TCG_PRIlx "\n",
                                (uintptr_t)&rx_data_gen_ptr[i], rx_data_gen_ptr[i]);
                    } else {
                        qemu_build_not_reached();
                    }
                }
            }
            fprintf(logfile, "\n");
            qemu_log_unlock(logfile);
        }
    }

    qatomic_set(&tcg_ctx->code_gen_ptr, (void *)
        ROUND_UP((uintptr_t)gen_code_buf + gen_code_size + search_size,
                 CODE_GEN_ALIGN));

    /* init jump list */
    qemu_spin_init(&tb->jmp_lock);
    tb->jmp_list_head = (uintptr_t)NULL;
    tb->jmp_list_next[0] = (uintptr_t)NULL;
    tb->jmp_list_next[1] = (uintptr_t)NULL;
    tb->jmp_dest[0] = (uintptr_t)NULL;
    tb->jmp_dest[1] = (uintptr_t)NULL;

    /* init original jump addresses which have been set during tcg_gen_code() */
    if (tb->jmp_reset_offset[0] != TB_JMP_OFFSET_INVALID) {
        tb_reset_jump(tb, 0);
    }
    if (tb->jmp_reset_offset[1] != TB_JMP_OFFSET_INVALID) {
        tb_reset_jump(tb, 1);
    }

    /*
     * Insert TB into the corresponding region tree before publishing it
     * through QHT. Otherwise rewinding happened in the TB might fail to
     * lookup itself using host PC.
     */
    tcg_tb_insert(tb);

    /*
     * If the TB is not associated with a physical RAM page then it must be
     * a temporary one-insn TB.
     *
     * Such TBs must be added to region trees in order to make sure that
     * restore_state_to_opc() - which on some architectures is not limited to
     * rewinding, but also affects exception handling! - is called when such a
     * TB causes an exception.
     *
     * At the same time, temporary one-insn TBs must be executed at most once,
     * because subsequent reads from, e.g., I/O memory may return different
     * values. So return early before attempting to link to other TBs or add
     * to the QHT.
     */
    if (tb_page_addr0(tb) == -1) {
        assert_no_pages_locked();
        late_tb_end(cpu, s, tb, late_ticket, 1);
        return tb;
    }

    /*
     * No explicit memory barrier is required -- tb_link_page() makes the
     * TB visible in a consistent state.
     */
    existing_tb = tb_link_page(tb);
    assert_no_pages_locked();

    /* if the TB already exists, discard what we just translated */
    if (unlikely(existing_tb != tb)) {
        uintptr_t orig_aligned = (uintptr_t)gen_code_buf;

        orig_aligned -= ROUND_UP(sizeof(*tb), qemu_icache_linesize);
        qatomic_set(&tcg_ctx->code_gen_ptr, (void *)orig_aligned);
        late_tb_end(cpu, s, tb, late_ticket, 2);
        tcg_tb_remove(tb);
        return existing_tb;
    }
    late_tb_end(cpu, s, tb, late_ticket, 0);
    return tb;
}

/* user-mode: call with mmap_lock held */
void tb_check_watchpoint(CPUState *cpu, uintptr_t retaddr)
{
    TranslationBlock *tb;

    assert_memory_lock();

    tb = tcg_tb_lookup(retaddr);
    if (tb) {
        /* We can use retranslation to find the PC.  */
        cpu_restore_state_from_tb(cpu, tb, retaddr);
        tb_phys_invalidate(tb, -1);
    } else {
        /* The exception probably happened in a helper.  The CPU state should
           have been saved before calling it. Fetch the PC from there.  */
        CPUArchState *env = cpu_env(cpu);
        TCGTBCPUState s = cpu->cc->tcg_ops->get_tb_cpu_state(cpu);
        tb_page_addr_t addr = get_page_addr_code(env, s.pc);

        if (addr != -1) {
            tb_invalidate_phys_range(cpu, addr, addr);
        }
    }
}

#ifndef CONFIG_USER_ONLY
/*
 * In deterministic execution mode, instructions doing device I/Os
 * must be at the end of the TB.
 *
 * Called by softmmu_template.h, with iothread mutex not held.
 */
void cpu_io_recompile(CPUState *cpu, uintptr_t retaddr)
{
    TranslationBlock *tb;
    const CPUClass *cc = cpu->cc;
    uint32_t n;

    tb = tcg_tb_lookup(retaddr);
    if (!tb) {
        cpu_abort(cpu, "cpu_io_recompile: could not find TB for pc=%p",
                  (void *)retaddr);
    }
    cpu_restore_state_from_tb(cpu, tb, retaddr);
    late_tb_io(cpu, tb);
    /* Remember the I/O boundary before discarding this longer TB. The
     * current instruction still follows the normal one-instruction replay
     * below, including precise state restore and IRQ/plugin rules. */
    if (cpu->cc->tcg_ops->io_recompile_hint &&
        cpu->cc->tcg_ops->io_recompile_hint(cpu)) {
        qemu_thread_jit_write();
        tb_phys_invalidate(tb, -1);
        qemu_thread_jit_execute();
    }


    /*
     * Some guests must re-execute the branch when re-executing a delay
     * slot instruction.  When this is the case, adjust icount and N
     * to account for the re-execution of the branch.
     */
    n = 1;
    if (cc->tcg_ops->io_recompile_replay_branch &&
        cc->tcg_ops->io_recompile_replay_branch(cpu, tb)) {
        cpu->neg.icount_decr.u16.low++;
        n = 2;
    }

    /*
     * Exit the loop and potentially generate a new TB executing the
     * just the I/O insns. We also limit instrumentation to memory
     * operations only (which execute after completion) so we don't
     * double instrument the instruction. Also don't let an IRQ sneak
     * in before we execute it.
     */
    cpu->cflags_next_tb = curr_cflags(cpu) | CF_MEMI_ONLY | CF_NOIRQ | n;

    if (qemu_loglevel_mask(CPU_LOG_EXEC)) {
        vaddr pc = cpu->cc->get_pc(cpu);
        if (qemu_log_in_addr_range(pc)) {
            qemu_log("cpu_io_recompile: rewound execution of TB to %016"
                     VADDR_PRIx "\n", pc);
        }
    }

    cpu_loop_exit_noexc(cpu);
}

#endif /* CONFIG_USER_ONLY */

/*
 * Called by generic code at e.g. cpu reset after cpu creation,
 * therefore we must be prepared to allocate the jump cache.
 */
void tcg_flush_jmp_cache(CPUState *cpu)
{
    CPUJumpCache *jc = cpu->tb_jmp_cache;

    /* During early initialization, the cache may not yet be allocated. */
    if (unlikely(jc == NULL)) {
        return;
    }

    for (int i = 0; i < TB_JMP_CACHE_SIZE; i++) {
        qatomic_set(&jc->array[i].tb, NULL);
        qatomic_set(&jc->victim[i].tb, NULL);
    }
}


/* Isolated experiment: do not change remote invalidation or cache lookup.
 * In particular CF_PCREL invalidation can flush another running vCPU. */
static bool jump_sparse, jump_flush_observe;
typedef struct JumpFlushSample {
    uint64_t virt, wall, thread, slots;
    bool sparse;
} JumpFlushSample;
static struct {
    uint64_t calls, slots, wall, thread;
    unsigned samples;
    JumpFlushSample sample[64];
} jump_flush_stats[8];

static void jump_flush_dump(void)
{
    for (unsigned c = 0; c < ARRAY_SIZE(jump_flush_stats); c++) {
        if (!jump_flush_stats[c].calls) { continue; }
        fprintf(stderr, "TLBJUMP cpu=%u calls=%" PRIu64 " slots=%" PRIu64
                " wall_ns=%" PRIu64 " thread_ns=%" PRIu64 " sparse=%d\n",
                c, jump_flush_stats[c].calls, jump_flush_stats[c].slots,
                jump_flush_stats[c].wall, jump_flush_stats[c].thread,
                jump_sparse);
        for (unsigned i = 0; i < jump_flush_stats[c].samples; i++) {
            JumpFlushSample *p = &jump_flush_stats[c].sample[i];
            fprintf(stderr, "TLBJUMPONE cpu=%u virt=%" PRIu64
                    " wall_ns=%" PRIu64 " thread_ns=%" PRIu64
                    " slots=%" PRIu64 " sparse=%d\n",
                    c, p->virt, p->wall, p->thread, p->slots, p->sparse);
        }
    }
}

static void __attribute__((constructor)) jump_flush_init(void)
{
    jump_sparse = getenv("TC4X_TB_SPARSE_FLUSH") != NULL;
    jump_flush_observe = getenv("TC4X_TB_FLUSH_TRACE") != NULL;
    if (jump_flush_observe) { atexit(jump_flush_dump); }
}

void tcg_flush_jmp_cache_tlb(CPUState *cpu)
{
    CPUJumpCache *jc = cpu->tb_jmp_cache;
    bool sparse = jump_sparse && qemu_cpu_is_self(cpu);
    bool observe = jump_flush_observe && cpu->cpu_index < 8;
    uint64_t wall = 0, thread = 0, slots = TB_JMP_CACHE_SIZE;

    if (!jc) { return; }
    if (observe) {
        wall = g_get_monotonic_time() * 1000;
        thread = trace_thread_cpu_ns();
    }
    if (!sparse) {
        /* No bitmap access: this remains safe for a non-owner caller. */
        tcg_flush_jmp_cache(cpu);
    } else {
        slots = 0;
        for (unsigned w = 0; w < ARRAY_SIZE(jc->occupied); w++) {
            uint64_t used = jc->occupied[w];
            jc->occupied[w] = 0;
            while (used) {
                unsigned h = w * 64 + ctz64(used);
                used &= used - 1;
                qatomic_set(&jc->array[h].tb, NULL);
                qatomic_set(&jc->victim[h].tb, NULL);
                slots++;
            }
        }
    }
    if (observe) {
        unsigned c = cpu->cpu_index;
        uint64_t dt = trace_thread_cpu_ns() - thread;
        uint64_t dw = g_get_monotonic_time() * 1000 - wall;
        jump_flush_stats[c].calls++;
        jump_flush_stats[c].slots += slots;
        jump_flush_stats[c].wall += dw;
        jump_flush_stats[c].thread += dt;
        if (jump_flush_stats[c].samples < 64) {
            JumpFlushSample *p = &jump_flush_stats[c].sample[
                jump_flush_stats[c].samples++];
            *p = (JumpFlushSample) { .virt = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                .wall = dw, .thread = dt, .slots = slots, .sparse = sparse };
        }
    }
}
