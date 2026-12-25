/*
 *  Copyright (c) 2012-2014 Bastian Koppelmann C-Lab/University Paderborn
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
#include "accel/tcg/cpu-loop.h"
#include "hw/intc/tc4x_ir.h"
#include "system/tc4x_timeline.h"
#include "exec/icount.h"
#include "cpu.h"
#include CONFIG_DEVICES
#include "system/tc4x_task_mmio_diag.h"
#include "fields.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "system/tc4x_irq_window_diag.h"
#include "exec/cpu-common.h"
#include "exec/translation-block.h"
#include "exec/target_page.h"
#include "qemu/log.h"
#include "qemu/host-utils.h"
#include "hw/tricore/tc4x_peripheral_time.h"
#include "exec/cpu-interrupt.h"
#include "exec/helper-proto.h"
#include "accel/tcg/internal-common.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "qemu/plugin.h"
#include "qemu/typedefs.h"
#include <zlib.h> /* for crc32 */

static uint32_t call_trace_targets[8];
static unsigned call_trace_target_count;
static bool ret_context_rw;

#define TIMELINE_EXCEPTION_DEPTH 64
typedef struct TimelineExceptionFrame {
    uint64_t token;
    uint32_t frame;
    unsigned source;
    bool irq;
} TimelineExceptionFrame;
static TimelineExceptionFrame
    timeline_exception_frames[8][TIMELINE_EXCEPTION_DEPTH];
static unsigned timeline_exception_depth[8];
static uint64_t timeline_exception_token;

static unsigned device_assist_steps;
static bool device_assist_report;
static uint64_t device_assist_attempts[8], device_assist_due[8];
static uint64_t device_assist_busy[8], device_assist_ran[8];

static void device_assist_dump(void)
{
    for (unsigned i = 0; i < ARRAY_SIZE(device_assist_attempts); i++) {
        fprintf(stderr, "DEVICEASSIST cpu=%u attempts=%" PRIu64
                " due=%" PRIu64 " busy=%" PRIu64 " ran=%" PRIu64 "\n",
                i, device_assist_attempts[i], device_assist_due[i],
                device_assist_busy[i], device_assist_ran[i]);
    }
}

static void __attribute__((constructor)) device_assist_init(void)
{
    const char *setting = getenv("TC4X_DEVICE_ASSIST");

    if (setting) {
        device_assist_steps =
            MIN(64, MAX(1, g_ascii_strtoull(setting, NULL, 0)));
    }
    device_assist_report = getenv("TC4X_DEVICE_ASSIST_STATS") != NULL;
    if (device_assist_report) {
        atexit(device_assist_dump);
    }
}


/* Isolated scheduling experiment, disabled unless requested at translation.
 * Active CPUs assist due virtual timers under the BQL, outside MMIO callbacks.
 * No deadline or virtual clock is changed. Not a release implementation. */
/* Isolated host scheduling experiment. Only the current QEMU CPU thread
 * changes policy; guest interrupt priorities and clocks remain untouched.
 * A per-interrupt CPU-time budget bounds elevated execution. */
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
typedef struct IrqRtLocal {
    bool initialized, enabled, in_irq, elevated, limited;
    bool request_valid;
    unsigned request_source, request_owner;
    int policy;
    struct sched_param param;
    int64_t started, budget;
    uint64_t sequence;
    unsigned owner;
    uint32_t mask;
} IrqRtLocal;
static __thread IrqRtLocal irq_rt;
static uint64_t irq_rt_boosts[8], irq_rt_limits[8], irq_rt_restores[8];
static gsize irq_rt_dump_registered;
static bool irq_rt_at_entry, irq_rt_entry_probe, irq_rt_request_only;
static bool irq_rt_stm_only;
static uint64_t irq_rt_request_closes[8];
static unsigned irq_rt_entry_seen[8];
static void irq_rt_update(CPUTriCoreState *env);

static void __attribute__((constructor)) irq_rt_entry_init(void)
{
    irq_rt_at_entry = getenv("TC4X_IRQ_RT_ENTRY") != NULL;
    irq_rt_entry_probe = getenv("TC4X_IRQ_RT_ENTRY_PROBE") != NULL;
    irq_rt_request_only = getenv("TC4X_IRQ_RT_REQUEST") != NULL;
    irq_rt_stm_only = getenv("TC4X_IRQ_RT_STM_ONLY") != NULL;
}

static void irq_rt_dump(void)
{
    for (unsigned i = 0; i < 8; i++) {
        fprintf(stderr, "IRQRT cpu=%u boosts=%" PRIu64 " limits=%" PRIu64
                " restores=%" PRIu64 "\n", i,
                qatomic_read(&irq_rt_boosts[i]),
                qatomic_read(&irq_rt_limits[i]),
                qatomic_read(&irq_rt_restores[i]));
        if (irq_rt_request_only) {
            fprintf(stderr, "IRQREQUEST cpu=%u closes=%" PRIu64 "\n",
                    i, qatomic_read(&irq_rt_request_closes[i]));
        }
    }
}

static int64_t irq_rt_thread_ns(void)
{
    struct timespec t;
    int rc = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    assert(rc == 0);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void irq_rt_restore(CPUTriCoreState *env)
{
    unsigned index = env_cpu(env)->cpu_index;
    if (irq_rt.elevated) {
        tc4x_irq_window_event(14, irq_rt.request_source);
        int rc = pthread_setschedparam(pthread_self(), irq_rt.policy,
                                      &irq_rt.param);
        assert(rc == 0);
        irq_rt.elevated = false;
        if (index < 8) { qatomic_inc(&irq_rt_restores[index]); }
    }
}

/* A host scheduling hint only: acknowledge opens the request window;
 * the owning CPU's matching SRC.CLRR closes it. The architectural request
 * is still cleared by the original router path, even when already pending. */
void tricore_diagnostic_irq_request_begin(CPUTriCoreState *env, unsigned source)
{
    if (irq_rt_request_only) {
        TC4xIRState *ir = TRICORE_CPU(env_cpu(env))->ir;
        /* TC4x SoC wires STM VM1 SR2/SR3 to 10/11 + 16 * core (0..5).
         * This optional host policy filter selects hardware timer sources,
         * regardless of their configured TOS; never match guest PCs. */
        bool stm = ir && ir->tc4x_mode && source < 96 &&
                   ((source & 15) == 10 || (source & 15) == 11);
        irq_rt.request_valid = !irq_rt_stm_only || stm;
        irq_rt.request_owner = env_cpu(env)->cpu_index;
        irq_rt.request_source = source;
    }
}

void tricore_diagnostic_irq_request_end(CPUTriCoreState *env, unsigned source)
{
    unsigned index = env_cpu(env)->cpu_index;
    if (irq_rt_request_only && irq_rt.request_valid &&
        irq_rt.request_owner == index && irq_rt.request_source == source) {
        irq_rt.request_valid = false;
        irq_rt_restore(env);
        irq_rt.limited = true;
        if (index < 8) { qatomic_inc(&irq_rt_request_closes[index]); }
    }
}

/* Temporary cpu_exec exit restores host policy. Reentry may protect the
 * remainder of the same request, using its original CPU-time budget. */
void tricore_diagnostic_irq_rt_enter(CPUTriCoreState *env)
{
    tc4x_irq_window_event(17, (irq_rt.request_valid ? 4 : 0) |
                            (irq_rt.limited ? 2 : 0) | irq_rt.elevated);
    if (irq_rt_request_only && irq_rt.request_valid) { irq_rt_update(env); }
}

void tricore_diagnostic_irq_rt_exit(CPUTriCoreState *env)
{
    tc4x_irq_window_event(16, (irq_rt.request_valid ? 4 : 0) |
                            (irq_rt.limited ? 2 : 0) | irq_rt.elevated);
    irq_rt_restore(env);

}

/* CCPN can be nonzero in ordinary critical sections. Only actual
 * interrupt entry opens a scheduling budget; return/trap closes it.
 * Nested IRQs get their own bounded budget. Returning conservatively
 * drops the boost even if the interrupted context was another ISR. */
void tricore_diagnostic_irq_rt_boundary(CPUTriCoreState *env, bool entry)
{
    tc4x_irq_window_event(18, entry);
    env->diagnostic_irq_rt_active = entry;
    if (entry) {
        unsigned index = env_cpu(env)->cpu_index;
        env->diagnostic_irq_rt_sequence++;
        /* Protect the first guest ISR instruction too. The periodic assist
         * may otherwise run only after the vulnerable STM read/write window.
         * Original CPU-time budget and return/trap/pause restoration apply. */
        if (irq_rt_at_entry) {
            irq_rt_update(env);
        }
        if (irq_rt_entry_probe && index < 8 &&
            qatomic_cmpxchg(&irq_rt_entry_seen[index], 0, 1) == 0) {
            int policy;
            struct sched_param param;
            int rc = pthread_getschedparam(pthread_self(), &policy, &param);
            assert(rc == 0);
            fprintf(stderr, "IRQRTENTRY cpu=%u sequence=%" PRIu64
                    " immediate=%u policy=%d priority=%d\n", index,
                    env->diagnostic_irq_rt_sequence, irq_rt_at_entry,
                    policy, param.sched_priority);
        }
    } else {
        irq_rt.request_valid = false;
        irq_rt_restore(env);
        irq_rt.in_irq = false;
        irq_rt.limited = false;
    }
}

static void irq_rt_update(CPUTriCoreState *env)
{
    unsigned index = env_cpu(env)->cpu_index;
    bool active = env->diagnostic_irq_rt_active &&
        (!irq_rt_request_only || (irq_rt.request_valid &&
                                 irq_rt.request_owner == index));
    int64_t now;

    if (!irq_rt.initialized) {
        const char *budget = getenv("TC4X_IRQ_RT_NS");
        const char *mask = getenv("TC4X_IRQ_RT_MASK");
        irq_rt.initialized = true;
        irq_rt.enabled = getenv("TC4X_IRQ_RT") != NULL;
        /* The new request scope requires a real-time helper cadence to
         * enforce its CPU budget. Never boost with icount or without the
         * per-TB assistance hook, which would leave an endless ISR unbounded. */
        if (irq_rt_request_only &&
            (icount_enabled() || !getenv("TC4X_TIMER_ASSIST"))) {
            irq_rt.enabled = false;
        }
        irq_rt.mask = mask ? g_ascii_strtoull(mask, NULL, 0) & 0xff : 0xff;
        irq_rt.budget = budget ? MAX(1000, MIN(200000000,
            g_ascii_strtoll(budget, NULL, 10))) : 200000;
        if (irq_rt.enabled) {
            int rc = pthread_getschedparam(pthread_self(), &irq_rt.policy,
                                          &irq_rt.param);
            assert(rc == 0);
            if (g_once_init_enter(&irq_rt_dump_registered)) {
                atexit(irq_rt_dump);
                g_once_init_leave(&irq_rt_dump_registered, 1);
            }
        }
    }
    if (!irq_rt.enabled || index >= 8) { return; }
    /* Scope the isolated scheduling experiment to selected vCPUs. Check the
     * current index even in round-robin TCG, where one thread owns many CPUs.
     * Excluded CPUs must never inherit a preceding CPU's elevated policy. */
    if (!(irq_rt.mask & (1u << index))) {
        irq_rt_restore(env);
        irq_rt.in_irq = false;
        irq_rt.limited = false;
        return;
    }
    if (!active) {
        irq_rt_restore(env);
        irq_rt.in_irq = false;
        irq_rt.limited = false;
        return;
    }
    if (irq_rt.owner != index ||
        irq_rt.sequence != env->diagnostic_irq_rt_sequence) {
        irq_rt_restore(env);
        irq_rt.owner = index;
        irq_rt.sequence = env->diagnostic_irq_rt_sequence;
        irq_rt.in_irq = false;
        irq_rt.limited = false;
    }
    if (irq_rt.limited) { return; }
    now = irq_rt_thread_ns();
    if (!irq_rt.in_irq) {
        irq_rt.in_irq = true;
        irq_rt.started = now;
    } else if (now - irq_rt.started >= irq_rt.budget) {
        tc4x_irq_window_event(15, now - irq_rt.started);
        irq_rt_restore(env);
        irq_rt.limited = true;
        qatomic_inc(&irq_rt_limits[index]);
        return;
    }
    if (!irq_rt.elevated) {
        struct sched_param param = { .sched_priority = 1 };
        int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &param);
        if (rc) {
            fprintf(stderr, "IRQRT_ERROR cpu=%u error=%d\n", index, rc);
            irq_rt.enabled = false;
            return;
        }
        irq_rt.elevated = true;
        tc4x_irq_window_event(13, irq_rt.request_source);
        qatomic_inc(&irq_rt_boosts[index]);
    }
}
#else
void tricore_diagnostic_irq_request_begin(CPUTriCoreState *env, unsigned source) { }
void tricore_diagnostic_irq_request_end(CPUTriCoreState *env, unsigned source) { }
void tricore_diagnostic_irq_rt_enter(CPUTriCoreState *env) { }
void tricore_diagnostic_irq_rt_exit(CPUTriCoreState *env) { }
void tricore_diagnostic_irq_rt_boundary(CPUTriCoreState *env, bool entry) { }
static void irq_rt_update(CPUTriCoreState *env) { }
#endif


/* Each slot has only its owning vCPU writer; dumped after CPU shutdown. */
static struct { uint64_t attempted, busy, ran, stale; } assist_try_stats[8];
static bool assist_try_enabled, assist_try_report;
static bool assist_defer_irq;
static unsigned assist_batch;
static int64_t assist_budget_ns;
static int64_t assist_boot_interval;
static unsigned assist_boot_steps;
static int64_t assist_boot_window_ns;
static uint64_t assist_deferred[8];

static void assist_try_dump(void)
{
    for (unsigned i = 0; i < ARRAY_SIZE(assist_try_stats); i++) {
        fprintf(stderr, "TIMERTRY core=%u attempts=%" PRIu64
                " busy=%" PRIu64 " ran=%" PRIu64 " stale=%" PRIu64 "\n",
                i, assist_try_stats[i].attempted, assist_try_stats[i].busy,
                assist_try_stats[i].ran, assist_try_stats[i].stale);
        fprintf(stderr, "TIMERDEFER core=%u skipped=%" PRIu64 "\n",
                i, assist_deferred[i]);
    }
    fprintf(stderr, "TIMERBATCH callbacks=%u\n", assist_batch);
    fprintf(stderr, "TIMERBUDGET ns=%" PRId64 "\n", assist_budget_ns);
}

void HELPER(diagnostic_timer_assist)(CPUTriCoreState *env, uint32_t pc)
{
    /* One owning vCPU writes each slot. Keep independent hot deadlines
     * off the same host cache line (64 bytes on the Pi4 and x86 test host).
     * This changes only storage layout, not check cadence or guest time. */
    static struct {
        int64_t ns;
        uint8_t padding[64 - sizeof(int64_t)];
    } next_check[8] QEMU_ALIGNED(64);
    static __thread int64_t interval;
    static __thread unsigned steps;
    static __thread bool thread_mode_only;
    int64_t now;
    bool held;
    unsigned index = env_cpu(env)->cpu_index;

    static gsize initialized;
    if (g_once_init_enter(&initialized)) {
        assist_try_enabled = getenv("TC4X_TIMER_TRYLOCK") != NULL &&
                             !icount_enabled();
        assist_try_report = getenv("TC4X_TIMER_TRYLOCK_STATS") != NULL;
        assist_defer_irq = getenv("TC4X_TIMER_DEFER_IRQ") != NULL &&
                           !icount_enabled();
        const char *batch = getenv("TC4X_TIMER_BATCH");
        /* 0 keeps the existing unbounded behavior.  The bounded experiment
         * is opt-in: both 8 and 64 callbacks reduced DDS throughput in the
         * 2026-10-19 A/B runs, so it is not a safe default. */
        assist_batch = 0;
        if (batch) {
            int requested = atoi(batch);
            if (requested > 0) {
                assist_batch = MIN(1024, requested);
            }
        }
        const char *budget = getenv("TC4X_TIMER_BUDGET_US");
        assist_budget_ns = 0;
        if (budget) {
            int64_t requested = g_ascii_strtoll(budget, NULL, 10);
            if (requested > 0) {
                assist_budget_ns = MIN(10000000LL, requested * 1000LL);
            }
        }
        if (assist_try_report) {
            atexit(assist_try_dump);
        }
        const char *boot_interval = getenv("TC4X_TIMER_ASSIST_BOOT");
        const char *boot_steps = getenv("TC4X_TIMER_ASSIST_BOOT_STEPS");
        const char *boot_window = getenv("TC4X_TIMER_ASSIST_BOOT_WINDOW_MS");
        assist_boot_interval = boot_interval ?
            MAX(1, g_ascii_strtoll(boot_interval, NULL, 10)) : 0;
        assist_boot_steps = boot_steps ?
            MIN(64, MAX(1, g_ascii_strtoull(boot_steps, NULL, 10))) : 0;
        assist_boot_window_ns = boot_window ?
            MAX(0, g_ascii_strtoll(boot_window, NULL, 10)) * 1000000LL : 0;
        g_once_init_leave(&initialized, 1);
    }
    irq_rt_update(env);
    if (index >= ARRAY_SIZE(next_check)) { return; }
    if (!interval) {
        const char *setting = getenv("TC4X_TIMER_ASSIST");
        interval = setting ? MAX(1, g_ascii_strtoll(setting, NULL, 10)) : 10000;
        setting = getenv("TC4X_TIMER_STEPS");
        steps = setting ? MIN(64, MAX(1, atoi(setting))) : 8;
        thread_mode_only = getenv("TC4X_ASSIST_THREAD_MODE") != NULL;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool boot_assist = assist_boot_interval && assist_boot_steps &&
                       now < assist_boot_window_ns;
    unsigned current_interval = boot_assist ? assist_boot_interval : interval;
    env->diagnostic_timer_budget = boot_assist ? assist_boot_steps : steps;
    /* Optional timer assistance is not part of executing a guest IRQ.
     * Leave dispatch to the main loop/other vCPUs during a known ISR.
     * No clock or mandatory device access is delayed here.  The marker
     * comes from real IRQ entry, never from CCPN in ordinary tasks.
     * Nested return/trap clears it conservatively, enabling assistance
     * early; this is solely a host-work placement hint. */
    if (assist_defer_irq && env->diagnostic_irq_rt_active) {
        if (assist_try_report) { assist_deferred[index]++; }
        return;
    }
    /* The optional vCPU assist is only a scheduling aid. Do not execute
     * unrelated peripheral callbacks inside an interrupt handler. The normal
     * main-loop timers and device MMIO synchronization remain active; there
     * is no deadline, interrupt priority, or virtual clock adjustment. */
    if (thread_mode_only && icr_get_ccpn(env)) {
        return;
    }

    if (now < next_check[index].ns) { return; }
    next_check[index].ns = now + current_interval;
    /* Read the timer list under its own lock first. Do not serialize all
     * running CPUs on the BQL when no callback is due. A newly armed timer
     * keeps the original bounded next-check and normal main-loop delivery. */
    if (!qemu_clock_expired(QEMU_CLOCK_VIRTUAL)) {
        return;
    }
    held = bql_locked();
    if (!held) {
        if (assist_try_enabled) {
            if (assist_try_report) { assist_try_stats[index].attempted++; }
            if (!bql_trylock()) {
                if (assist_try_report) { assist_try_stats[index].busy++; }
                return;
            }
            /* Another dispatcher may have consumed the event meanwhile.
             * The next guest boundary and the main loop remain eligible. */
            if (!qemu_clock_expired(QEMU_CLOCK_VIRTUAL)) {
                if (assist_try_report) { assist_try_stats[index].stale++; }
                bql_unlock();
                return;
            }
            if (assist_try_report) { assist_try_stats[index].ran++; }
        } else {
            bql_lock();
        }
    }
    env->PC = pc;
    bool ran = qemu_clock_run_timers_bounded(QEMU_CLOCK_VIRTUAL, assist_batch,
                                             assist_budget_ns);
    if (ran && (assist_batch || assist_budget_ns) &&
        qemu_clock_expired(QEMU_CLOCK_VIRTUAL)) {
        /* The bounded batch deliberately left due callbacks for the main
         * loop.  Wake it now instead of waiting for the next poll deadline;
         * otherwise the assist turns into timer starvation. */
        qemu_clock_notify(QEMU_CLOCK_VIRTUAL);
    }
    if (!held) { bql_unlock(); }
}

void HELPER(diagnostic_device_assist)(CPUTriCoreState *env, uint32_t pc)
{
#ifdef CONFIG_TC4DX_SOC
    bool held;
    unsigned index = env_cpu(env)->cpu_index;

    if (!device_assist_steps || icount_enabled() || index >= 8) {
        return;
    }
    env->diagnostic_device_budget = device_assist_steps;
    device_assist_attempts[index]++;
    if (!tc4x_peripheral_sync_pending(index)) {
        return;
    }
    device_assist_due[index]++;
    held = bql_locked();
    if (!held && !bql_trylock()) {
        device_assist_busy[index]++;
        return;
    }
    env->PC = pc;
    tc4x_peripheral_sync_due();
    device_assist_ran[index]++;
    if (!held) {
        bql_unlock();
    }
#endif
}

void HELPER(diagnostic_combined_assist)(CPUTriCoreState *env, uint32_t pc)
{
    /*
     * Preserve the original TB-start order. The translator uses this helper
     * only when both budgets have the same reload cadence.
     */
    HELPER(diagnostic_device_assist)(env, pc);
    HELPER(diagnostic_timer_assist)(env, pc);
}

const void *HELPER(tricore_lookup_tb_ptr)(CPUTriCoreState *env)
{
    CPUState *cpu = env_cpu(env);
    TCGTBCPUState state = { 0 };

    cpu_get_tb_cpu_state(env, &state.pc, &state.cs_base, &state.flags);
    state.cflags = curr_cflags(cpu);
    return tcg_lookup_tb_ptr_from_state(cpu, state);
}

/* TC4Dx UM 4.3.1.10: a quadword may require 1..3 SRI transactions;
 * multi-transaction data accesses are not single-copy atomic as a whole.
 * Preserve each naturally aligned doubleword/word transaction. 16-aligned
 * RAM retains the stronger 128-bit guarantee. Never split MMIO/watchpoints
 * or cross-page operands here; retain their exclusive fallback before I/O.
 * The translator checks the complete operand before any writes. Standard
 * softmmu stores retain APU, dirty/code invalidation and plugin handling.
 */
void HELPER(st_dd)(CPUTriCoreState *env, uint32_t addr,
                  uint64_t lower, uint64_t upper)
{
    CPUState *cpu = env_cpu(env);
    uintptr_t ra = GETPC();
    int mmu_idx = cpu_mmu_index(cpu, false);

    if (tcg_cflags_has(cpu, CF_PARALLEL) && !cpu_in_exclusive_context(cpu)) {
        void *host = NULL;
        int flags;

        if ((addr & 3) ||
            (addr & ~TARGET_PAGE_MASK) > TARGET_PAGE_SIZE - 16) {
            cpu_loop_exit_atomic(cpu, ra);
        }
        flags = probe_access_flags(env, addr, 16, MMU_DATA_STORE, mmu_idx,
                                   true, &host, ra);
        if (flags || !host || (((uintptr_t)host ^ addr) & 15)) {
            cpu_loop_exit_atomic(cpu, ra);
        }
        if (addr & 7) {
            cpu_stl_le_data_ra(env, addr, (uint32_t)lower, ra);
            cpu_stq_le_data_ra(env, addr + 4,
                              (lower >> 32) | (upper << 32), ra);
            cpu_stl_le_data_ra(env, addr + 12, upper >> 32, ra);
        } else if (addr & 15) {
            cpu_stq_le_data_ra(env, addr, lower, ra);
            cpu_stq_le_data_ra(env, addr + 8, upper, ra);
        } else {
            cpu_st16_mmu(env, addr, int128_make128(lower, upper),
                         make_memop_idx(MO_LE | MO_128 | MO_ALIGN_16,
                                        mmu_idx), ra);
        }
        return;
    }
    cpu_stq_le_data_ra(env, addr, lower, ra);
    cpu_stq_le_data_ra(env, addr + 8, upper, ra);
}

uint32_t HELPER(icr_read)(CPUTriCoreState *env)
{
    return tricore_cpu_icr_read(env);
}



/* Isolated 1009 ZCUP CPU0 trace. Each ring has one CPU writer. */
static struct { int64_t ns; uint32_t pc, sp, a5, d2, d15, icr; } spi_return_ring[1024];
static unsigned spi_return_count;
static void spi_return_dump(void)
{
    unsigned n = spi_return_count;
    for (unsigned i = n > 1024 ? n - 1024 : 0; i < n; i++) {
        unsigned p = i % 1024;
        fprintf(stderr, "SPIRETURN %u t=%" PRId64
                " pc=%08x sp=%08x a5=%08x d2=%08x d15=%08x icr=%08x\n",
                i, spi_return_ring[p].ns, spi_return_ring[p].pc,
                spi_return_ring[p].sp, spi_return_ring[p].a5,
                spi_return_ring[p].d2, spi_return_ring[p].d15, spi_return_ring[p].icr);
    }
}
void HELPER(diagnostic_spi_return)(CPUTriCoreState *env, uint32_t pc)
{
    unsigned p;
    if (env_cpu(env)->cpu_index != 0) { return; }
    if (!spi_return_count) { atexit(spi_return_dump); }
    p = spi_return_count % 1024;
    spi_return_ring[p].ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    spi_return_ring[p].pc = pc; spi_return_ring[p].sp = env->gpr_a[10];
    spi_return_ring[p].a5 = env->gpr_a[5]; spi_return_ring[p].d2 = env->gpr_d[2];
    spi_return_ring[p].d15 = env->gpr_d[15];
    spi_return_ring[p].icr = tricore_cpu_icr_read(env);
    spi_return_count++;
}

/* Bounded image-specific diagnostic; not for maintained or released builds. */
void HELPER(diagnostic_pointer)(CPUTriCoreState *env, uint32_t pc)
{
    static unsigned count;
    uint32_t addr = pc < 0x80163000 ? env->gpr_a[12] : env->gpr_a[10];
    uint32_t val = 0;
    if (env_cpu(env)->cpu_index != 0 || count >= 1000) {
        return;
    }
    if (addr >= 0x70000000 && addr <= 0x7003fff0) {
        val = cpu_ldl_le_data_ra(env, addr, GETPC());
    }
    count++;
    fprintf(stderr, "PTRTRACE pc=%08x sp=%08x addr=%08x mem=%08x A5=%08x A15=%08x D8=%08x D15=%08x\n",
            pc, env->gpr_a[10], addr, val, env->gpr_a[5], env->gpr_a[15],
            env->gpr_d[8], env->gpr_d[15]);
}

/* Exception helpers */

G_NORETURN void tricore_raise_exception(CPUTriCoreState *env,
                                      uint8_t tclass, uint8_t tin, uintptr_t pc)
{
    CPUState *cpu = env_cpu(env);
    if (env->csa_access) {
        /* TC1.8 Vol1 6.3.4: a failed implicit context save/restore cannot
         * take an ordinary trap that would attempt another context save. */
        tclass = TRAPC_CTX_MNG;
        tin = TIN3_FCU;
    }
    env->csa_access = false;
    cpu->exception_index = tclass;
    env->tin = tin;
    if (tricore_has_feature(env, TRICORE_FEATURE_18) &&
        tclass == TRAPC_CTX_MNG && tin == TIN3_FCD) {
        env->SYSCON |= MASK_SYSCON_FCD_SF;
    }
    cpu_loop_exit_restore(cpu, pc);
}

void HELPER(raise_exception)(CPUTriCoreState *env, uint32_t tclass, uint32_t tin)
{
    tricore_raise_exception(env, tclass, tin, 0);
}

/* Addressing mode helper */

static uint16_t reverse16(uint16_t val)
{
    uint8_t high = (uint8_t)(val >> 8);
    uint8_t low  = (uint8_t)(val & 0xff);

    uint16_t rh, rl;

    rl = (uint16_t)((high * 0x0202020202ULL & 0x010884422010ULL) % 1023);
    rh = (uint16_t)((low * 0x0202020202ULL & 0x010884422010ULL) % 1023);

    return (rh << 8) | rl;
}

uint32_t HELPER(br_update)(uint32_t reg)
{
    uint32_t index = reg & 0xffff;
    uint32_t incr  = reg >> 16;
    uint32_t new_index = reverse16(reverse16(index) + reverse16(incr));
    return reg - index + new_index;
}

uint32_t HELPER(circ_update)(uint32_t reg, uint32_t off)
{
    uint32_t index = reg & 0xffff;
    uint32_t length = reg >> 16;
    int32_t new_index = index + off;
    if (new_index < 0) {
        new_index += length;
    } else {
        new_index %= length;
    }
    return reg - index + new_index;
}

static uint32_t ssov32(CPUTriCoreState *env, int64_t arg)
{
    uint32_t ret;
    int64_t max_pos = INT32_MAX;
    int64_t max_neg = INT32_MIN;
    if (arg > max_pos) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        ret = (uint32_t)max_pos;
    } else {
        if (arg < max_neg) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            ret = (uint32_t)max_neg;
        } else {
            env->PSW_USB_V = 0;
            ret = (uint32_t)arg;
        }
    }
    env->PSW_USB_AV = arg ^ arg * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    return ret;
}

static uint32_t suov32_pos(CPUTriCoreState *env, uint64_t arg)
{
    uint32_t ret;
    uint64_t max_pos = UINT32_MAX;
    if (arg > max_pos) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        ret = (uint32_t)max_pos;
    } else {
        env->PSW_USB_V = 0;
        ret = (uint32_t)arg;
     }
    env->PSW_USB_AV = arg ^ arg * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    return ret;
}

static uint32_t suov32_neg(CPUTriCoreState *env, int64_t arg)
{
    uint32_t ret;

    if (arg < 0) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        ret = 0;
    } else {
        env->PSW_USB_V = 0;
        ret = (uint32_t)arg;
    }
    env->PSW_USB_AV = arg ^ arg * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    return ret;
}

static uint32_t ssov16(CPUTriCoreState *env, int32_t hw0, int32_t hw1)
{
    int32_t max_pos = INT16_MAX;
    int32_t max_neg = INT16_MIN;
    int32_t av0, av1;

    env->PSW_USB_V = 0;
    av0 = hw0 ^ hw0 * 2u;
    if (hw0 > max_pos) {
        env->PSW_USB_V = (1 << 31);
        hw0 = max_pos;
    } else if (hw0 < max_neg) {
        env->PSW_USB_V = (1 << 31);
        hw0 = max_neg;
    }

    av1 = hw1 ^ hw1 * 2u;
    if (hw1 > max_pos) {
        env->PSW_USB_V = (1 << 31);
        hw1 = max_pos;
    } else if (hw1 < max_neg) {
        env->PSW_USB_V = (1 << 31);
        hw1 = max_neg;
    }

    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = (av0 | av1) << 16;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    return (hw0 & 0xffff) | (hw1 << 16);
}

static uint32_t suov16(CPUTriCoreState *env, int32_t hw0, int32_t hw1)
{
    int32_t max_pos = UINT16_MAX;
    int32_t av0, av1;

    env->PSW_USB_V = 0;
    av0 = hw0 ^ hw0 * 2u;
    if (hw0 > max_pos) {
        env->PSW_USB_V = (1 << 31);
        hw0 = max_pos;
    } else if (hw0 < 0) {
        env->PSW_USB_V = (1 << 31);
        hw0 = 0;
    }

    av1 = hw1 ^ hw1 * 2u;
    if (hw1 > max_pos) {
        env->PSW_USB_V = (1 << 31);
        hw1 = max_pos;
    } else if (hw1 < 0) {
        env->PSW_USB_V = (1 << 31);
        hw1 = 0;
    }

    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = (av0 | av1) << 16;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    return (hw0 & 0xffff) | (hw1 << 16);
}

uint32_t HELPER(add_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t result = t1 + t2;
    return ssov32(env, result);
}

uint64_t HELPER(add64_ssov)(CPUTriCoreState *env, uint64_t r1, uint64_t r2)
{
    uint64_t result;
    int64_t ovf;

    result = r1 + r2;
    ovf = (result ^ r1) & ~(r1 ^ r2);
    env->PSW_USB_AV = (result ^ result * 2u) >> 32;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    if (ovf < 0) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        /* ext_ret > MAX_INT */
        if ((int64_t)r1 >= 0) {
            result = INT64_MAX;
        /* ext_ret < MIN_INT */
        } else {
            result = INT64_MIN;
        }
    } else {
        env->PSW_USB_V = 0;
    }
    return result;
}

uint32_t HELPER(add_h_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t ret_hw0, ret_hw1;

    ret_hw0 = sextract32(r1, 0, 16) + sextract32(r2, 0, 16);
    ret_hw1 = sextract32(r1, 16, 16) + sextract32(r2, 16, 16);
    return ssov16(env, ret_hw0, ret_hw1);
}

uint32_t HELPER(addr_h_ssov)(CPUTriCoreState *env, uint64_t r1, uint32_t r2_l,
                            uint32_t r2_h)
{
    int64_t mul_res0 = sextract64(r1, 0, 32);
    int64_t mul_res1 = sextract64(r1, 32, 32);
    int64_t r2_low = sextract64(r2_l, 0, 32);
    int64_t r2_high = sextract64(r2_h, 0, 32);
    int64_t result0, result1;
    uint32_t ovf0, ovf1;
    uint32_t avf0, avf1;

    ovf0 = ovf1 = 0;

    result0 = r2_low + mul_res0 + 0x8000;
    result1 = r2_high + mul_res1 + 0x8000;

    avf0 = result0 * 2u;
    avf0 = result0 ^ avf0;
    avf1 = result1 * 2u;
    avf1 = result1 ^ avf1;

    if (result0 > INT32_MAX) {
        ovf0 = (1 << 31);
        result0 = INT32_MAX;
    } else if (result0 < INT32_MIN) {
        ovf0 = (1 << 31);
        result0 = INT32_MIN;
    }

    if (result1 > INT32_MAX) {
        ovf1 = (1 << 31);
        result1 = INT32_MAX;
    } else if (result1 < INT32_MIN) {
        ovf1 = (1 << 31);
        result1 = INT32_MIN;
    }

    env->PSW_USB_V = ovf0 | ovf1;
    env->PSW_USB_SV |= env->PSW_USB_V;

    env->PSW_USB_AV = avf0 | avf1;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return (result1 & 0xffff0000ULL) | ((result0 >> 16) & 0xffffULL);
}

uint32_t HELPER(addsur_h_ssov)(CPUTriCoreState *env, uint64_t r1, uint32_t r2_l,
                              uint32_t r2_h)
{
    int64_t mul_res0 = sextract64(r1, 0, 32);
    int64_t mul_res1 = sextract64(r1, 32, 32);
    int64_t r2_low = sextract64(r2_l, 0, 32);
    int64_t r2_high = sextract64(r2_h, 0, 32);
    int64_t result0, result1;
    uint32_t ovf0, ovf1;
    uint32_t avf0, avf1;

    ovf0 = ovf1 = 0;

    result0 = r2_low - mul_res0 + 0x8000;
    result1 = r2_high + mul_res1 + 0x8000;

    avf0 = result0 * 2u;
    avf0 = result0 ^ avf0;
    avf1 = result1 * 2u;
    avf1 = result1 ^ avf1;

    if (result0 > INT32_MAX) {
        ovf0 = (1 << 31);
        result0 = INT32_MAX;
    } else if (result0 < INT32_MIN) {
        ovf0 = (1 << 31);
        result0 = INT32_MIN;
    }

    if (result1 > INT32_MAX) {
        ovf1 = (1 << 31);
        result1 = INT32_MAX;
    } else if (result1 < INT32_MIN) {
        ovf1 = (1 << 31);
        result1 = INT32_MIN;
    }

    env->PSW_USB_V = ovf0 | ovf1;
    env->PSW_USB_SV |= env->PSW_USB_V;

    env->PSW_USB_AV = avf0 | avf1;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return (result1 & 0xffff0000ULL) | ((result0 >> 16) & 0xffffULL);
}


uint32_t HELPER(add_suov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int64_t t1 = extract64(r1, 0, 32);
    int64_t t2 = extract64(r2, 0, 32);
    int64_t result = t1 + t2;
    return suov32_pos(env, result);
}

uint32_t HELPER(add_h_suov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t ret_hw0, ret_hw1;

    ret_hw0 = extract32(r1, 0, 16) + extract32(r2, 0, 16);
    ret_hw1 = extract32(r1, 16, 16) + extract32(r2, 16, 16);
    return suov16(env, ret_hw0, ret_hw1);
}

uint32_t HELPER(sub_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t result = t1 - t2;
    return ssov32(env, result);
}

uint64_t HELPER(sub64_ssov)(CPUTriCoreState *env, uint64_t r1, uint64_t r2)
{
    uint64_t result;
    int64_t ovf;

    result = r1 - r2;
    ovf = (result ^ r1) & (r1 ^ r2);
    env->PSW_USB_AV = (result ^ result * 2u) >> 32;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    if (ovf < 0) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        /* ext_ret > MAX_INT */
        if ((int64_t)r1 >= 0) {
            result = INT64_MAX;
        /* ext_ret < MIN_INT */
        } else {
            result = INT64_MIN;
        }
    } else {
        env->PSW_USB_V = 0;
    }
    return result;
}

uint32_t HELPER(sub_h_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t ret_hw0, ret_hw1;

    ret_hw0 = sextract32(r1, 0, 16) - sextract32(r2, 0, 16);
    ret_hw1 = sextract32(r1, 16, 16) - sextract32(r2, 16, 16);
    return ssov16(env, ret_hw0, ret_hw1);
}

uint32_t HELPER(subr_h_ssov)(CPUTriCoreState *env, uint64_t r1, uint32_t r2_l,
                            uint32_t r2_h)
{
    int64_t mul_res0 = sextract64(r1, 0, 32);
    int64_t mul_res1 = sextract64(r1, 32, 32);
    int64_t r2_low = sextract64(r2_l, 0, 32);
    int64_t r2_high = sextract64(r2_h, 0, 32);
    int64_t result0, result1;
    uint32_t ovf0, ovf1;
    uint32_t avf0, avf1;

    ovf0 = ovf1 = 0;

    result0 = r2_low - mul_res0 + 0x8000;
    result1 = r2_high - mul_res1 + 0x8000;

    avf0 = result0 * 2u;
    avf0 = result0 ^ avf0;
    avf1 = result1 * 2u;
    avf1 = result1 ^ avf1;

    if (result0 > INT32_MAX) {
        ovf0 = (1 << 31);
        result0 = INT32_MAX;
    } else if (result0 < INT32_MIN) {
        ovf0 = (1 << 31);
        result0 = INT32_MIN;
    }

    if (result1 > INT32_MAX) {
        ovf1 = (1 << 31);
        result1 = INT32_MAX;
    } else if (result1 < INT32_MIN) {
        ovf1 = (1 << 31);
        result1 = INT32_MIN;
    }

    env->PSW_USB_V = ovf0 | ovf1;
    env->PSW_USB_SV |= env->PSW_USB_V;

    env->PSW_USB_AV = avf0 | avf1;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return (result1 & 0xffff0000ULL) | ((result0 >> 16) & 0xffffULL);
}

uint32_t HELPER(subadr_h_ssov)(CPUTriCoreState *env, uint64_t r1, uint32_t r2_l,
                              uint32_t r2_h)
{
    int64_t mul_res0 = sextract64(r1, 0, 32);
    int64_t mul_res1 = sextract64(r1, 32, 32);
    int64_t r2_low = sextract64(r2_l, 0, 32);
    int64_t r2_high = sextract64(r2_h, 0, 32);
    int64_t result0, result1;
    uint32_t ovf0, ovf1;
    uint32_t avf0, avf1;

    ovf0 = ovf1 = 0;

    result0 = r2_low + mul_res0 + 0x8000;
    result1 = r2_high - mul_res1 + 0x8000;

    avf0 = result0 * 2u;
    avf0 = result0 ^ avf0;
    avf1 = result1 * 2u;
    avf1 = result1 ^ avf1;

    if (result0 > INT32_MAX) {
        ovf0 = (1 << 31);
        result0 = INT32_MAX;
    } else if (result0 < INT32_MIN) {
        ovf0 = (1 << 31);
        result0 = INT32_MIN;
    }

    if (result1 > INT32_MAX) {
        ovf1 = (1 << 31);
        result1 = INT32_MAX;
    } else if (result1 < INT32_MIN) {
        ovf1 = (1 << 31);
        result1 = INT32_MIN;
    }

    env->PSW_USB_V = ovf0 | ovf1;
    env->PSW_USB_SV |= env->PSW_USB_V;

    env->PSW_USB_AV = avf0 | avf1;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return (result1 & 0xffff0000ULL) | ((result0 >> 16) & 0xffffULL);
}

uint32_t HELPER(sub_suov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int64_t t1 = extract64(r1, 0, 32);
    int64_t t2 = extract64(r2, 0, 32);
    int64_t result = t1 - t2;
    return suov32_neg(env, result);
}

uint32_t HELPER(sub_h_suov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t ret_hw0, ret_hw1;

    ret_hw0 = extract32(r1, 0, 16) - extract32(r2, 0, 16);
    ret_hw1 = extract32(r1, 16, 16) - extract32(r2, 16, 16);
    return suov16(env, ret_hw0, ret_hw1);
}

uint32_t HELPER(mul_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t result = t1 * t2;
    return ssov32(env, result);
}

uint32_t HELPER(mul_suov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int64_t t1 = extract64(r1, 0, 32);
    int64_t t2 = extract64(r2, 0, 32);
    int64_t result = t1 * t2;

    return suov32_pos(env, result);
}

uint32_t HELPER(sha_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int32_t t2 = sextract64(r2, 0, 6);
    int64_t result;
    if (t2 == 0) {
        result = t1;
    } else if (t2 > 0) {
        result = t1 << t2;
    } else {
        result = t1 >> -t2;
    }
    return ssov32(env, result);
}

uint32_t HELPER(abs_ssov)(CPUTriCoreState *env, uint32_t r1)
{
    uint32_t result;
    result = ((int32_t)r1 >= 0) ? r1 : (0 - r1);
    return ssov32(env, result);
}

uint32_t HELPER(abs_h_ssov)(CPUTriCoreState *env, uint32_t r1)
{
    int32_t ret_h0, ret_h1;

    ret_h0 = sextract32(r1, 0, 16);
    ret_h0 = (ret_h0 >= 0) ? ret_h0 : (0 - ret_h0);

    ret_h1 = sextract32(r1, 16, 16);
    ret_h1 = (ret_h1 >= 0) ? ret_h1 : (0 - ret_h1);

    return ssov16(env, ret_h0, ret_h1);
}

uint32_t HELPER(absdif_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t result;

    if (t1 > t2) {
        result = t1 - t2;
    } else {
        result = t2 - t1;
    }
    return ssov32(env, result);
}

uint32_t HELPER(absdif_h_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t t1, t2;
    int32_t ret_h0, ret_h1;

    t1 = sextract32(r1, 0, 16);
    t2 = sextract32(r2, 0, 16);
    if (t1 > t2) {
        ret_h0 = t1 - t2;
    } else {
        ret_h0 = t2 - t1;
    }

    t1 = sextract32(r1, 16, 16);
    t2 = sextract32(r2, 16, 16);
    if (t1 > t2) {
        ret_h1 = t1 - t2;
    } else {
        ret_h1 = t2 - t1;
    }

    return ssov16(env, ret_h0, ret_h1);
}

uint32_t HELPER(madd32_ssov)(CPUTriCoreState *env, uint32_t r1,
                            uint32_t r2, uint32_t r3)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t result;

    result = t2 + (t1 * t3);
    return ssov32(env, result);
}

uint32_t HELPER(madd32_suov)(CPUTriCoreState *env, uint32_t r1,
                            uint32_t r2, uint32_t r3)
{
    uint64_t t1 = extract64(r1, 0, 32);
    uint64_t t2 = extract64(r2, 0, 32);
    uint64_t t3 = extract64(r3, 0, 32);
    int64_t result;

    result = t2 + (t1 * t3);
    return suov32_pos(env, result);
}

uint64_t HELPER(madd64_ssov)(CPUTriCoreState *env, uint32_t r1,
                            uint64_t r2, uint32_t r3)
{
    uint64_t ret, ovf;
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t mul;

    mul = t1 * t3;
    ret = mul + r2;
    ovf = (ret ^ mul) & ~(mul ^ r2);

    t1 = ret >> 32;
    env->PSW_USB_AV = t1 ^ t1 * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    if ((int64_t)ovf < 0) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        /* ext_ret > MAX_INT */
        if (mul >= 0) {
            ret = INT64_MAX;
        /* ext_ret < MIN_INT */
        } else {
            ret = INT64_MIN;
        }
    } else {
        env->PSW_USB_V = 0;
    }

    return ret;
}

uint32_t
HELPER(madd32_q_add_ssov)(CPUTriCoreState *env, uint64_t r1, uint64_t r2)
{
    int64_t result;

    result = (r1 + r2);

    env->PSW_USB_AV = (result ^ result * 2u);
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    /* we do the saturation by hand, since we produce an overflow on the host
       if the mul before was (0x80000000 * 0x80000000) << 1). If this is the
       case, we flip the saturated value. */
    if (r2 == 0x8000000000000000LL) {
        if (result > 0x7fffffffLL) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            result = INT32_MIN;
        } else if (result < -0x80000000LL) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            result = INT32_MAX;
        } else {
            env->PSW_USB_V = 0;
        }
    } else {
        if (result > 0x7fffffffLL) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            result = INT32_MAX;
        } else if (result < -0x80000000LL) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            result = INT32_MIN;
        } else {
            env->PSW_USB_V = 0;
        }
    }
    return (uint32_t)result;
}

uint64_t HELPER(madd64_q_ssov)(CPUTriCoreState *env, uint64_t r1, uint32_t r2,
                              uint32_t r3, uint32_t n)
{
    int64_t t1 = (int64_t)r1;
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t result, mul;
    int64_t ovf;

    mul = (t2 * t3) << n;
    result = mul + t1;

    env->PSW_USB_AV = (result ^ result * 2u) >> 32;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    ovf = (result ^ mul) & ~(mul ^ t1);
    /* we do the saturation by hand, since we produce an overflow on the host
       if the mul was (0x80000000 * 0x80000000) << 1). If this is the
       case, we flip the saturated value. */
    if ((r2 == 0x80000000) && (r3 == 0x80000000) && (n == 1)) {
        if (ovf >= 0) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            /* ext_ret > MAX_INT */
            if (mul < 0) {
                result = INT64_MAX;
            /* ext_ret < MIN_INT */
            } else {
               result = INT64_MIN;
            }
        } else {
            env->PSW_USB_V = 0;
        }
    } else {
        if (ovf < 0) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            /* ext_ret > MAX_INT */
            if (mul >= 0) {
                result = INT64_MAX;
            /* ext_ret < MIN_INT */
            } else {
               result = INT64_MIN;
            }
        } else {
            env->PSW_USB_V = 0;
        }
    }
    return (uint64_t)result;
}

uint32_t HELPER(maddr_q_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2,
                             uint32_t r3, uint32_t n)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t mul, ret;

    if ((t2 == -0x8000ll) && (t3 == -0x8000ll) && (n == 1)) {
        mul = 0x7fffffff;
    } else {
        mul = (t2 * t3) << n;
    }

    ret = t1 + mul + 0x8000;

    env->PSW_USB_AV = ret ^ ret * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    if (ret > 0x7fffffffll) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV |= env->PSW_USB_V;
        ret = INT32_MAX;
    } else if (ret < -0x80000000ll) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV |= env->PSW_USB_V;
        ret = INT32_MIN;
    } else {
        env->PSW_USB_V = 0;
    }
    return ret & 0xffff0000ll;
}

uint64_t HELPER(madd64_suov)(CPUTriCoreState *env, uint32_t r1,
                            uint64_t r2, uint32_t r3)
{
    uint64_t ret, mul;
    uint64_t t1 = extract64(r1, 0, 32);
    uint64_t t3 = extract64(r3, 0, 32);

    mul = t1 * t3;
    ret = mul + r2;

    t1 = ret >> 32;
    env->PSW_USB_AV = t1 ^ t1 * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    if (ret < r2) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        /* saturate */
        ret = UINT64_MAX;
    } else {
        env->PSW_USB_V = 0;
    }
    return ret;
}

uint32_t HELPER(msub32_ssov)(CPUTriCoreState *env, uint32_t r1,
                            uint32_t r2, uint32_t r3)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t result;

    result = t2 - (t1 * t3);
    return ssov32(env, result);
}

uint32_t HELPER(msub32_suov)(CPUTriCoreState *env, uint32_t r1,
                            uint32_t r2, uint32_t r3)
{
    uint64_t t1 = extract64(r1, 0, 32);
    uint64_t t2 = extract64(r2, 0, 32);
    uint64_t t3 = extract64(r3, 0, 32);
    uint64_t result;
    uint64_t mul;

    mul = (t1 * t3);
    result = t2 - mul;

    env->PSW_USB_AV = result ^ result * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    /* we calculate ovf by hand here, because the multiplication can overflow on
       the host, which would give false results if we compare to less than
       zero */
    if (mul > t2) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        result = 0;
    } else {
        env->PSW_USB_V = 0;
    }
    return result;
}

uint64_t HELPER(msub64_ssov)(CPUTriCoreState *env, uint32_t r1,
                            uint64_t r2, uint32_t r3)
{
    uint64_t ret, ovf;
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t mul;

    mul = t1 * t3;
    ret = r2 - mul;
    ovf = (ret ^ r2) & (mul ^ r2);

    t1 = ret >> 32;
    env->PSW_USB_AV = t1 ^ t1 * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    if ((int64_t)ovf < 0) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        /* ext_ret > MAX_INT */
        if (mul < 0) {
            ret = INT64_MAX;
        /* ext_ret < MIN_INT */
        } else {
            ret = INT64_MIN;
        }
    } else {
        env->PSW_USB_V = 0;
    }
    return ret;
}

uint64_t HELPER(msub64_suov)(CPUTriCoreState *env, uint32_t r1,
                            uint64_t r2, uint32_t r3)
{
    uint64_t ret, mul;
    uint64_t t1 = extract64(r1, 0, 32);
    uint64_t t3 = extract64(r3, 0, 32);

    mul = t1 * t3;
    ret = r2 - mul;

    t1 = ret >> 32;
    env->PSW_USB_AV = t1 ^ t1 * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    if (ret > r2) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV = (1 << 31);
        /* saturate */
        ret = 0;
    } else {
        env->PSW_USB_V = 0;
    }
    return ret;
}

uint32_t
HELPER(msub32_q_sub_ssov)(CPUTriCoreState *env, uint64_t r1, uint64_t r2)
{
    int64_t result;
    int64_t t1 = (int64_t)r1;
    int64_t t2 = (int64_t)r2;

    result = t1 - t2;

    env->PSW_USB_AV = (result ^ result * 2u);
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    /* we do the saturation by hand, since we produce an overflow on the host
       if the mul before was (0x80000000 * 0x80000000) << 1). If this is the
       case, we flip the saturated value. */
    if (r2 == 0x8000000000000000LL) {
        if (result > 0x7fffffffLL) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            result = INT32_MIN;
        } else if (result < -0x80000000LL) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            result = INT32_MAX;
        } else {
            env->PSW_USB_V = 0;
        }
    } else {
        if (result > 0x7fffffffLL) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            result = INT32_MAX;
        } else if (result < -0x80000000LL) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            result = INT32_MIN;
        } else {
            env->PSW_USB_V = 0;
        }
    }
    return (uint32_t)result;
}

uint64_t HELPER(msub64_q_ssov)(CPUTriCoreState *env, uint64_t r1, uint32_t r2,
                              uint32_t r3, uint32_t n)
{
    int64_t t1 = (int64_t)r1;
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t result, mul;
    int64_t ovf;

    mul = (t2 * t3) << n;
    result = t1 - mul;

    env->PSW_USB_AV = (result ^ result * 2u) >> 32;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    ovf = (result ^ t1) & (t1 ^ mul);
    /* we do the saturation by hand, since we produce an overflow on the host
       if the mul before was (0x80000000 * 0x80000000) << 1). If this is the
       case, we flip the saturated value. */
    if (mul == 0x8000000000000000LL) {
        if (ovf >= 0) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            /* ext_ret > MAX_INT */
            if (mul >= 0) {
                result = INT64_MAX;
            /* ext_ret < MIN_INT */
            } else {
               result = INT64_MIN;
            }
        } else {
            env->PSW_USB_V = 0;
        }
    } else {
        if (ovf < 0) {
            env->PSW_USB_V = (1 << 31);
            env->PSW_USB_SV = (1 << 31);
            /* ext_ret > MAX_INT */
            if (mul < 0) {
                result = INT64_MAX;
            /* ext_ret < MIN_INT */
            } else {
               result = INT64_MIN;
            }
        } else {
            env->PSW_USB_V = 0;
        }
    }

    return (uint64_t)result;
}

uint32_t HELPER(msubr_q_ssov)(CPUTriCoreState *env, uint32_t r1, uint32_t r2,
                             uint32_t r3, uint32_t n)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t mul, ret;

    if ((t2 == -0x8000ll) && (t3 == -0x8000ll) && (n == 1)) {
        mul = 0x7fffffff;
    } else {
        mul = (t2 * t3) << n;
    }

    ret = t1 - mul + 0x8000;

    env->PSW_USB_AV = ret ^ ret * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    if (ret > 0x7fffffffll) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV |= env->PSW_USB_V;
        ret = INT32_MAX;
    } else if (ret < -0x80000000ll) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV |= env->PSW_USB_V;
        ret = INT32_MIN;
    } else {
        env->PSW_USB_V = 0;
    }
    return ret & 0xffff0000ll;
}

uint32_t HELPER(abs_b)(CPUTriCoreState *env, uint32_t arg)
{
    int32_t b, i;
    int32_t ovf = 0;
    int32_t avf = 0;
    int32_t ret = 0;

    for (i = 0; i < 4; i++) {
        b = sextract32(arg, i * 8, 8);
        b = (b >= 0) ? b : (0 - b);
        ovf |= (b > 0x7F) || (b < -0x80);
        avf |= b ^ b * 2u;
        ret |= (b & 0xff) << (i * 8);
    }

    env->PSW_USB_V = ovf << 31;
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = avf << 24;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret;
}

uint32_t HELPER(abs_h)(CPUTriCoreState *env, uint32_t arg)
{
    int32_t h, i;
    int32_t ovf = 0;
    int32_t avf = 0;
    int32_t ret = 0;

    for (i = 0; i < 2; i++) {
        h = sextract32(arg, i * 16, 16);
        h = (h >= 0) ? h : (0 - h);
        ovf |= (h > 0x7FFF) || (h < -0x8000);
        avf |= h ^ h * 2u;
        ret |= (h & 0xffff) << (i * 16);
    }

    env->PSW_USB_V = ovf << 31;
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = avf << 16;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret;
}

uint32_t HELPER(absdif_b)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t b, i;
    int32_t extr_r2;
    int32_t ovf = 0;
    int32_t avf = 0;
    int32_t ret = 0;

    for (i = 0; i < 4; i++) {
        extr_r2 = sextract32(r2, i * 8, 8);
        b = sextract32(r1, i * 8, 8);
        b = (b > extr_r2) ? (b - extr_r2) : (extr_r2 - b);
        ovf |= (b > 0x7F) || (b < -0x80);
        avf |= b ^ b * 2u;
        ret |= (b & 0xff) << (i * 8);
    }

    env->PSW_USB_V = ovf << 31;
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = avf << 24;
    env->PSW_USB_SAV |= env->PSW_USB_AV;
    return ret;
}

uint32_t HELPER(absdif_h)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t h, i;
    int32_t extr_r2;
    int32_t ovf = 0;
    int32_t avf = 0;
    int32_t ret = 0;

    for (i = 0; i < 2; i++) {
        extr_r2 = sextract32(r2, i * 16, 16);
        h = sextract32(r1, i * 16, 16);
        h = (h > extr_r2) ? (h - extr_r2) : (extr_r2 - h);
        ovf |= (h > 0x7FFF) || (h < -0x8000);
        avf |= h ^ h * 2u;
        ret |= (h & 0xffff) << (i * 16);
    }

    env->PSW_USB_V = ovf << 31;
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = avf << 16;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret;
}

uint32_t HELPER(addr_h)(CPUTriCoreState *env, uint64_t r1, uint32_t r2_l,
                       uint32_t r2_h)
{
    int64_t mul_res0 = sextract64(r1, 0, 32);
    int64_t mul_res1 = sextract64(r1, 32, 32);
    int64_t r2_low = sextract64(r2_l, 0, 32);
    int64_t r2_high = sextract64(r2_h, 0, 32);
    int64_t result0, result1;
    uint32_t ovf0, ovf1;
    uint32_t avf0, avf1;

    ovf0 = ovf1 = 0;

    result0 = r2_low + mul_res0 + 0x8000;
    result1 = r2_high + mul_res1 + 0x8000;

    if ((result0 > INT32_MAX) || (result0 < INT32_MIN)) {
        ovf0 = (1 << 31);
    }

    if ((result1 > INT32_MAX) || (result1 < INT32_MIN)) {
        ovf1 = (1 << 31);
    }

    env->PSW_USB_V = ovf0 | ovf1;
    env->PSW_USB_SV |= env->PSW_USB_V;

    avf0 = result0 * 2u;
    avf0 = result0 ^ avf0;
    avf1 = result1 * 2u;
    avf1 = result1 ^ avf1;

    env->PSW_USB_AV = avf0 | avf1;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return (result1 & 0xffff0000ULL) | ((result0 >> 16) & 0xffffULL);
}

uint32_t HELPER(addsur_h)(CPUTriCoreState *env, uint64_t r1, uint32_t r2_l,
                         uint32_t r2_h)
{
    int64_t mul_res0 = sextract64(r1, 0, 32);
    int64_t mul_res1 = sextract64(r1, 32, 32);
    int64_t r2_low = sextract64(r2_l, 0, 32);
    int64_t r2_high = sextract64(r2_h, 0, 32);
    int64_t result0, result1;
    uint32_t ovf0, ovf1;
    uint32_t avf0, avf1;

    ovf0 = ovf1 = 0;

    result0 = r2_low - mul_res0 + 0x8000;
    result1 = r2_high + mul_res1 + 0x8000;

    if ((result0 > INT32_MAX) || (result0 < INT32_MIN)) {
        ovf0 = (1 << 31);
    }

    if ((result1 > INT32_MAX) || (result1 < INT32_MIN)) {
        ovf1 = (1 << 31);
    }

    env->PSW_USB_V = ovf0 | ovf1;
    env->PSW_USB_SV |= env->PSW_USB_V;

    avf0 = result0 * 2u;
    avf0 = result0 ^ avf0;
    avf1 = result1 * 2u;
    avf1 = result1 ^ avf1;

    env->PSW_USB_AV = avf0 | avf1;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return (result1 & 0xffff0000ULL) | ((result0 >> 16) & 0xffffULL);
}

uint32_t HELPER(maddr_q)(CPUTriCoreState *env, uint32_t r1, uint32_t r2,
                        uint32_t r3, uint32_t n)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t mul, ret;

    if ((t2 == -0x8000ll) && (t3 == -0x8000ll) && (n == 1)) {
        mul = 0x7fffffff;
    } else {
        mul = (t2 * t3) << n;
    }

    ret = t1 + mul + 0x8000;

    if ((ret > 0x7fffffffll) || (ret < -0x80000000ll)) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV |= env->PSW_USB_V;
    } else {
        env->PSW_USB_V = 0;
    }
    env->PSW_USB_AV = ret ^ ret * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret & 0xffff0000ll;
}

uint32_t HELPER(add_b)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t b, i;
    int32_t extr_r1, extr_r2;
    int32_t ovf = 0;
    int32_t avf = 0;
    uint32_t ret = 0;

    for (i = 0; i < 4; i++) {
        extr_r1 = sextract32(r1, i * 8, 8);
        extr_r2 = sextract32(r2, i * 8, 8);

        b = extr_r1 + extr_r2;
        ovf |= ((b > 0x7f) || (b < -0x80));
        avf |= b ^ b * 2u;
        ret |= ((b & 0xff) << (i*8));
    }

    env->PSW_USB_V = (ovf << 31);
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = avf << 24;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret;
}

uint32_t HELPER(add_h)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t h, i;
    int32_t extr_r1, extr_r2;
    int32_t ovf = 0;
    int32_t avf = 0;
    int32_t ret = 0;

    for (i = 0; i < 2; i++) {
        extr_r1 = sextract32(r1, i * 16, 16);
        extr_r2 = sextract32(r2, i * 16, 16);
        h = extr_r1 + extr_r2;
        ovf |= ((h > 0x7fff) || (h < -0x8000));
        avf |= h ^ h * 2u;
        ret |= (h & 0xffff) << (i * 16);
    }

    env->PSW_USB_V = (ovf << 31);
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = (avf << 16);
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret;
}

uint32_t HELPER(subr_h)(CPUTriCoreState *env, uint64_t r1, uint32_t r2_l,
                       uint32_t r2_h)
{
    int64_t mul_res0 = sextract64(r1, 0, 32);
    int64_t mul_res1 = sextract64(r1, 32, 32);
    int64_t r2_low = sextract64(r2_l, 0, 32);
    int64_t r2_high = sextract64(r2_h, 0, 32);
    int64_t result0, result1;
    uint32_t ovf0, ovf1;
    uint32_t avf0, avf1;

    ovf0 = ovf1 = 0;

    result0 = r2_low - mul_res0 + 0x8000;
    result1 = r2_high - mul_res1 + 0x8000;

    if ((result0 > INT32_MAX) || (result0 < INT32_MIN)) {
        ovf0 = (1 << 31);
    }

    if ((result1 > INT32_MAX) || (result1 < INT32_MIN)) {
        ovf1 = (1 << 31);
    }

    env->PSW_USB_V = ovf0 | ovf1;
    env->PSW_USB_SV |= env->PSW_USB_V;

    avf0 = result0 * 2u;
    avf0 = result0 ^ avf0;
    avf1 = result1 * 2u;
    avf1 = result1 ^ avf1;

    env->PSW_USB_AV = avf0 | avf1;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return (result1 & 0xffff0000ULL) | ((result0 >> 16) & 0xffffULL);
}

uint32_t HELPER(subadr_h)(CPUTriCoreState *env, uint64_t r1, uint32_t r2_l,
                         uint32_t r2_h)
{
    int64_t mul_res0 = sextract64(r1, 0, 32);
    int64_t mul_res1 = sextract64(r1, 32, 32);
    int64_t r2_low = sextract64(r2_l, 0, 32);
    int64_t r2_high = sextract64(r2_h, 0, 32);
    int64_t result0, result1;
    uint32_t ovf0, ovf1;
    uint32_t avf0, avf1;

    ovf0 = ovf1 = 0;

    result0 = r2_low + mul_res0 + 0x8000;
    result1 = r2_high - mul_res1 + 0x8000;

    if ((result0 > INT32_MAX) || (result0 < INT32_MIN)) {
        ovf0 = (1 << 31);
    }

    if ((result1 > INT32_MAX) || (result1 < INT32_MIN)) {
        ovf1 = (1 << 31);
    }

    env->PSW_USB_V = ovf0 | ovf1;
    env->PSW_USB_SV |= env->PSW_USB_V;

    avf0 = result0 * 2u;
    avf0 = result0 ^ avf0;
    avf1 = result1 * 2u;
    avf1 = result1 ^ avf1;

    env->PSW_USB_AV = avf0 | avf1;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return (result1 & 0xffff0000ULL) | ((result0 >> 16) & 0xffffULL);
}

uint32_t HELPER(msubr_q)(CPUTriCoreState *env, uint32_t r1, uint32_t r2,
                        uint32_t r3, uint32_t n)
{
    int64_t t1 = sextract64(r1, 0, 32);
    int64_t t2 = sextract64(r2, 0, 32);
    int64_t t3 = sextract64(r3, 0, 32);
    int64_t mul, ret;

    if ((t2 == -0x8000ll) && (t3 == -0x8000ll) && (n == 1)) {
        mul = 0x7fffffff;
    } else {
        mul = (t2 * t3) << n;
    }

    ret = t1 - mul + 0x8000;

    if ((ret > 0x7fffffffll) || (ret < -0x80000000ll)) {
        env->PSW_USB_V = (1 << 31);
        env->PSW_USB_SV |= env->PSW_USB_V;
    } else {
        env->PSW_USB_V = 0;
    }
    env->PSW_USB_AV = ret ^ ret * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret & 0xffff0000ll;
}

uint32_t HELPER(sub_b)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t b, i;
    int32_t extr_r1, extr_r2;
    int32_t ovf = 0;
    int32_t avf = 0;
    uint32_t ret = 0;

    for (i = 0; i < 4; i++) {
        extr_r1 = sextract32(r1, i * 8, 8);
        extr_r2 = sextract32(r2, i * 8, 8);

        b = extr_r1 - extr_r2;
        ovf |= ((b > 0x7f) || (b < -0x80));
        avf |= b ^ b * 2u;
        ret |= ((b & 0xff) << (i*8));
    }

    env->PSW_USB_V = (ovf << 31);
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = avf << 24;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret;
}

uint32_t HELPER(sub_h)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t h, i;
    int32_t extr_r1, extr_r2;
    int32_t ovf = 0;
    int32_t avf = 0;
    int32_t ret = 0;

    for (i = 0; i < 2; i++) {
        extr_r1 = sextract32(r1, i * 16, 16);
        extr_r2 = sextract32(r2, i * 16, 16);
        h = extr_r1 - extr_r2;
        ovf |= ((h > 0x7fff) || (h < -0x8000));
        avf |= h ^ h * 2u;
        ret |= (h & 0xffff) << (i * 16);
    }

    env->PSW_USB_V = (ovf << 31);
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = avf << 16;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret;
}

uint32_t HELPER(eq_b)(uint32_t r1, uint32_t r2)
{
    uint32_t ret, msk;
    int32_t i;

    ret = 0;
    msk = 0xff;
    for (i = 0; i < 4; i++) {
        if ((r1 & msk) == (r2 & msk)) {
            ret |= msk;
        }
        msk = msk << 8;
    }

    return ret;
}

uint32_t HELPER(eq_h)(uint32_t r1, uint32_t r2)
{
    int32_t ret = 0;

    if ((r1 & 0xffff) == (r2 & 0xffff)) {
        ret = 0xffff;
    }

    if ((r1 & 0xffff0000) == (r2 & 0xffff0000)) {
        ret |= 0xffff0000;
    }

    return ret;
}

uint32_t HELPER(eqany_b)(uint32_t r1, uint32_t r2)
{
    int32_t i;
    uint32_t ret = 0;

    for (i = 0; i < 4; i++) {
        ret |= (sextract32(r1,  i * 8, 8) == sextract32(r2,  i * 8, 8));
    }

    return ret;
}

uint32_t HELPER(eqany_h)(uint32_t r1, uint32_t r2)
{
    uint32_t ret;

    ret = (sextract32(r1, 0, 16) == sextract32(r2,  0, 16));
    ret |= (sextract32(r1, 16, 16) == sextract32(r2,  16, 16));

    return ret;
}

uint32_t HELPER(lt_b)(uint32_t r1, uint32_t r2)
{
    int32_t i;
    uint32_t ret = 0;

    for (i = 0; i < 4; i++) {
        if (sextract32(r1,  i * 8, 8) < sextract32(r2,  i * 8, 8)) {
            ret |= (0xff << (i * 8));
        }
    }

    return ret;
}

uint32_t HELPER(lt_bu)(uint32_t r1, uint32_t r2)
{
    int32_t i;
    uint32_t ret = 0;

    for (i = 0; i < 4; i++) {
        if (extract32(r1,  i * 8, 8) < extract32(r2,  i * 8, 8)) {
            ret |= (0xff << (i * 8));
        }
    }

    return ret;
}

uint32_t HELPER(lt_h)(uint32_t r1, uint32_t r2)
{
    uint32_t ret = 0;

    if (sextract32(r1,  0, 16) < sextract32(r2,  0, 16)) {
        ret |= 0xffff;
    }

    if (sextract32(r1,  16, 16) < sextract32(r2,  16, 16)) {
        ret |= 0xffff0000;
    }

    return ret;
}

uint32_t HELPER(lt_hu)(uint32_t r1, uint32_t r2)
{
    uint32_t ret = 0;

    if (extract32(r1,  0, 16) < extract32(r2,  0, 16)) {
        ret |= 0xffff;
    }

    if (extract32(r1,  16, 16) < extract32(r2,  16, 16)) {
        ret |= 0xffff0000;
    }

    return ret;
}

#define EXTREMA_H_B(name, op)                                 \
uint32_t HELPER(name ##_b)(uint32_t r1, uint32_t r2)         \
{                                                             \
    int32_t i, extr_r1, extr_r2;                              \
    uint32_t ret = 0;                                         \
                                                              \
    for (i = 0; i < 4; i++) {                                 \
        extr_r1 = sextract32(r1, i * 8, 8);                   \
        extr_r2 = sextract32(r2, i * 8, 8);                   \
        extr_r1 = (extr_r1 op extr_r2) ? extr_r1 : extr_r2;   \
        ret |= (extr_r1 & 0xff) << (i * 8);                   \
    }                                                         \
    return ret;                                               \
}                                                             \
                                                              \
uint32_t HELPER(name ##_bu)(uint32_t r1, uint32_t r2)        \
{                                                             \
    int32_t i;                                                \
    uint32_t extr_r1, extr_r2;                                \
    uint32_t ret = 0;                                         \
                                                              \
    for (i = 0; i < 4; i++) {                                 \
        extr_r1 = extract32(r1, i * 8, 8);                    \
        extr_r2 = extract32(r2, i * 8, 8);                    \
        extr_r1 = (extr_r1 op extr_r2) ? extr_r1 : extr_r2;   \
        ret |= (extr_r1 & 0xff) << (i * 8);                   \
    }                                                         \
    return ret;                                               \
}                                                             \
                                                              \
uint32_t HELPER(name ##_h)(uint32_t r1, uint32_t r2)         \
{                                                             \
    int32_t extr_r1, extr_r2;                                 \
    uint32_t ret = 0;                                         \
                                                              \
    extr_r1 = sextract32(r1, 0, 16);                          \
    extr_r2 = sextract32(r2, 0, 16);                          \
    ret = (extr_r1 op extr_r2) ? extr_r1 : extr_r2;           \
    ret = ret & 0xffff;                                       \
                                                              \
    extr_r1 = sextract32(r1, 16, 16);                         \
    extr_r2 = sextract32(r2, 16, 16);                         \
    extr_r1 = (extr_r1 op extr_r2) ? extr_r1 : extr_r2;       \
    ret |= extr_r1 << 16;                                     \
                                                              \
    return ret;                                               \
}                                                             \
                                                              \
uint32_t HELPER(name ##_hu)(uint32_t r1, uint32_t r2)        \
{                                                             \
    uint32_t extr_r1, extr_r2;                                \
    uint32_t ret = 0;                                         \
                                                              \
    extr_r1 = extract32(r1, 0, 16);                           \
    extr_r2 = extract32(r2, 0, 16);                           \
    ret = (extr_r1 op extr_r2) ? extr_r1 : extr_r2;           \
    ret = ret & 0xffff;                                       \
                                                              \
    extr_r1 = extract32(r1, 16, 16);                          \
    extr_r2 = extract32(r2, 16, 16);                          \
    extr_r1 = (extr_r1 op extr_r2) ? extr_r1 : extr_r2;       \
    ret |= extr_r1 << (16);                                   \
                                                              \
    return ret;                                               \
}                                                             \
                                                              \
uint64_t HELPER(ix##name)(uint64_t r1, uint32_t r2)            \
{                                                             \
    int64_t r2l, r2h, r1hl;                                   \
    uint64_t ret = 0;                                         \
                                                              \
    ret = ((r1 + 2) & 0xffff);                                \
    r2l = sextract64(r2, 0, 16);                              \
    r2h = sextract64(r2, 16, 16);                             \
    r1hl = sextract64(r1, 32, 16);                            \
                                                              \
    if ((r2l op ## = r2h) && (r2l op r1hl)) {                 \
        ret |= (r2l & 0xffff) << 32;                          \
        ret |= extract64(r1, 0, 16) << 16;                    \
    } else if ((r2h op r2l) && (r2h op r1hl)) {               \
        ret |= extract64(r2, 16, 16) << 32;                   \
        ret |= extract64(r1 + 1, 0, 16) << 16;                \
    } else {                                                  \
        ret |= r1 & 0xffffffff0000ull;                        \
    }                                                         \
    return ret;                                               \
}                                                             \
                                                              \
uint64_t HELPER(ix##name ##_u)(uint64_t r1, uint32_t r2)       \
{                                                             \
    int64_t r2l, r2h, r1hl;                                   \
    uint64_t ret = 0;                                         \
                                                              \
    ret = ((r1 + 2) & 0xffff);                                \
    r2l = extract64(r2, 0, 16);                               \
    r2h = extract64(r2, 16, 16);                              \
    r1hl = extract64(r1, 32, 16);                             \
                                                              \
    if ((r2l op ## = r2h) && (r2l op r1hl)) {                 \
        ret |= (r2l & 0xffff) << 32;                          \
        ret |= extract64(r1, 0, 16) << 16;                    \
    } else if ((r2h op r2l) && (r2h op r1hl)) {               \
        ret |= extract64(r2, 16, 16) << 32;                   \
        ret |= extract64(r1 + 1, 0, 16) << 16;                \
    } else {                                                  \
        ret |= r1 & 0xffffffff0000ull;                        \
    }                                                         \
    return ret;                                               \
}

EXTREMA_H_B(max, >)
EXTREMA_H_B(min, <)

#undef EXTREMA_H_B

uint32_t HELPER(clo_h)(uint32_t r1)
{
    uint32_t ret_hw0 = extract32(r1, 0, 16);
    uint32_t ret_hw1 = extract32(r1, 16, 16);

    ret_hw0 = clo32(ret_hw0 << 16);
    ret_hw1 = clo32(ret_hw1 << 16);

    if (ret_hw0 > 16) {
        ret_hw0 = 16;
    }
    if (ret_hw1 > 16) {
        ret_hw1 = 16;
    }

    return ret_hw0 | (ret_hw1 << 16);
}

uint32_t HELPER(clz_h)(uint32_t r1)
{
    uint32_t ret_hw0 = extract32(r1, 0, 16);
    uint32_t ret_hw1 = extract32(r1, 16, 16);

    ret_hw0 = clz32(ret_hw0 << 16);
    ret_hw1 = clz32(ret_hw1 << 16);

    if (ret_hw0 > 16) {
        ret_hw0 = 16;
    }
    if (ret_hw1 > 16) {
        ret_hw1 = 16;
    }

    return ret_hw0 | (ret_hw1 << 16);
}

uint32_t HELPER(cls_h)(uint32_t r1)
{
    uint32_t ret_hw0 = extract32(r1, 0, 16);
    uint32_t ret_hw1 = extract32(r1, 16, 16);

    ret_hw0 = clrsb32(ret_hw0 << 16);
    ret_hw1 = clrsb32(ret_hw1 << 16);

    if (ret_hw0 > 15) {
        ret_hw0 = 15;
    }
    if (ret_hw1 > 15) {
        ret_hw1 = 15;
    }

    return ret_hw0 | (ret_hw1 << 16);
}

uint32_t HELPER(sh)(uint32_t r1, uint32_t r2)
{
    int32_t shift_count = sextract32(r2, 0, 6);

    if (shift_count == -32) {
        return 0;
    } else if (shift_count < 0) {
        return r1 >> -shift_count;
    } else {
        return r1 << shift_count;
    }
}

uint32_t HELPER(sh_h)(uint32_t r1, uint32_t r2)
{
    int32_t ret_hw0, ret_hw1;
    int32_t shift_count;

    shift_count = sextract32(r2, 0, 5);

    if (shift_count == -16) {
        return 0;
    } else if (shift_count < 0) {
        ret_hw0 = extract32(r1, 0, 16) >> -shift_count;
        ret_hw1 = extract32(r1, 16, 16) >> -shift_count;
        return (ret_hw0 & 0xffff) | (ret_hw1 << 16);
    } else {
        ret_hw0 = extract32(r1, 0, 16) << shift_count;
        ret_hw1 = extract32(r1, 16, 16) << shift_count;
        return (ret_hw0 & 0xffff) | (ret_hw1 << 16);
    }
}

uint32_t HELPER(sha)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t shift_count;
    int64_t result, t1;
    uint32_t ret;

    shift_count = sextract32(r2, 0, 6);
    t1 = sextract32(r1, 0, 32);

    if (shift_count == 0) {
        env->PSW_USB_C = env->PSW_USB_V = 0;
        ret = r1;
    } else if (shift_count == -32) {
        env->PSW_USB_C = r1;
        env->PSW_USB_V = 0;
        ret = t1 >> 31;
    } else if (shift_count > 0) {
        result = t1 << shift_count;
        /* calc carry */
        env->PSW_USB_C = ((result & 0xffffffff00000000ULL) != 0);
        /* calc v */
        env->PSW_USB_V = (((result > 0x7fffffffLL) ||
                           (result < -0x80000000LL)) << 31);
        /* calc sv */
        env->PSW_USB_SV |= env->PSW_USB_V;
        ret = (uint32_t)result;
    } else {
        env->PSW_USB_V = 0;
        env->PSW_USB_C = (r1 & ((1 << -shift_count) - 1));
        ret = t1 >> -shift_count;
    }

    env->PSW_USB_AV = ret ^ ret * 2u;
    env->PSW_USB_SAV |= env->PSW_USB_AV;

    return ret;
}

uint32_t HELPER(sha_h)(uint32_t r1, uint32_t r2)
{
    int32_t shift_count;
    int32_t ret_hw0, ret_hw1;

    shift_count = sextract32(r2, 0, 5);

    if (shift_count == 0) {
        return r1;
    } else if (shift_count < 0) {
        ret_hw0 = sextract32(r1, 0, 16) >> -shift_count;
        ret_hw1 = sextract32(r1, 16, 16) >> -shift_count;
        return (ret_hw0 & 0xffff) | (ret_hw1 << 16);
    } else {
        ret_hw0 = sextract32(r1, 0, 16) << shift_count;
        ret_hw1 = sextract32(r1, 16, 16) << shift_count;
        return (ret_hw0 & 0xffff) | (ret_hw1 << 16);
    }
}

uint32_t HELPER(bmerge)(uint32_t r1, uint32_t r2)
{
    uint32_t i, ret;

    ret = 0;
    for (i = 0; i < 16; i++) {
        ret |= (r1 & 1) << (2 * i + 1);
        ret |= (r2 & 1) << (2 * i);
        r1 = r1 >> 1;
        r2 = r2 >> 1;
    }
    return ret;
}

uint64_t HELPER(bsplit)(uint32_t r1)
{
    int32_t i;
    uint64_t ret;

    ret = 0;
    for (i = 0; i < 32; i = i + 2) {
        /* even */
        ret |= (r1 & 1) << (i/2);
        r1 = r1 >> 1;
        /* odd */
        ret |= (uint64_t)(r1 & 1) << (i/2 + 32);
        r1 = r1 >> 1;
    }
    return ret;
}

uint32_t HELPER(parity)(uint32_t r1)
{
    uint32_t ret;
    uint32_t nOnes, i;

    ret = 0;
    nOnes = 0;
    for (i = 0; i < 8; i++) {
        ret ^= (r1 & 1);
        r1 = r1 >> 1;
    }
    /* second byte */
    nOnes = 0;
    for (i = 0; i < 8; i++) {
        nOnes ^= (r1 & 1);
        r1 = r1 >> 1;
    }
    ret |= nOnes << 8;
    /* third byte */
    nOnes = 0;
    for (i = 0; i < 8; i++) {
        nOnes ^= (r1 & 1);
        r1 = r1 >> 1;
    }
    ret |= nOnes << 16;
    /* fourth byte */
    nOnes = 0;
    for (i = 0; i < 8; i++) {
        nOnes ^= (r1 & 1);
        r1 = r1 >> 1;
    }
    ret |= nOnes << 24;

    return ret;
}

uint32_t HELPER(pack)(uint32_t carry, uint32_t r1_low, uint32_t r1_high,
                     uint32_t r2)
{
    uint32_t ret;
    int32_t fp_exp, fp_frac, temp_exp, fp_exp_frac;
    int32_t int_exp  = r1_high;
    int32_t int_mant = r1_low;
    uint32_t flag_rnd = (int_mant & (1 << 7)) && (
                        (int_mant & (1 << 8)) ||
                        (int_mant & 0x7f)     ||
                        (carry != 0));
    if (((int_mant & (1<<31)) == 0) && (int_exp == 255)) {
        fp_exp = 255;
        fp_frac = extract32(int_mant, 8, 23);
    } else if ((int_mant & (1<<31)) && (int_exp >= 127)) {
        fp_exp  = 255;
        fp_frac = 0;
    } else if ((int_mant & (1<<31)) && (int_exp <= -128)) {
        fp_exp  = 0;
        fp_frac = 0;
    } else if (int_mant == 0) {
        fp_exp  = 0;
        fp_frac = 0;
    } else {
        if (((int_mant & (1 << 31)) == 0)) {
            temp_exp = 0;
        } else {
            temp_exp = int_exp + 128;
        }
        fp_exp_frac = (((temp_exp & 0xff) << 23) |
                      extract32(int_mant, 8, 23))
                      + flag_rnd;
        fp_exp  = extract32(fp_exp_frac, 23, 8);
        fp_frac = extract32(fp_exp_frac, 0, 23);
    }
    ret = r2 & (1 << 31);
    ret = ret + (fp_exp << 23);
    ret = ret + (fp_frac & 0x7fffff);

    return ret;
}

uint64_t HELPER(unpack)(uint32_t arg1)
{
    int32_t fp_exp  = extract32(arg1, 23, 8);
    int32_t fp_frac = extract32(arg1, 0, 23);
    uint64_t ret;
    int32_t int_exp, int_mant;

    if (fp_exp == 255) {
        int_exp = 255;
        int_mant = (fp_frac << 7);
    } else if ((fp_exp == 0) && (fp_frac == 0)) {
        int_exp  = -127;
        int_mant = 0;
    } else if ((fp_exp == 0) && (fp_frac != 0)) {
        int_exp  = -126;
        int_mant = (fp_frac << 7);
    } else {
        int_exp  = fp_exp - 127;
        int_mant = (fp_frac << 7);
        int_mant |= (1 << 30);
    }
    ret = int_exp;
    ret = ret << 32;
    ret |= int_mant;

    return ret;
}

uint64_t HELPER(dvinit_b_13)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    uint64_t ret;
    int32_t abs_sig_dividend, abs_divisor;

    ret = sextract32(r1, 0, 32);
    ret = ret << 24;
    if (!((r1 & 0x80000000) == (r2 & 0x80000000))) {
        ret |= 0xffffff;
    }

    abs_sig_dividend = abs((int32_t)r1) >> 8;
    abs_divisor = abs((int32_t)r2);
    /* calc overflow
       ofv if (a/b >= 255) <=> (a/255 >= b) */
    env->PSW_USB_V = (abs_sig_dividend >= abs_divisor) << 31;
    env->PSW_USB_V = env->PSW_USB_V << 31;
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;

    return ret;
}

uint64_t HELPER(dvinit_b_131)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    uint64_t ret = sextract32(r1, 0, 32);

    ret = ret << 24;
    if (!((r1 & 0x80000000) == (r2 & 0x80000000))) {
        ret |= 0xffffff;
    }
    /* calc overflow */
    env->PSW_USB_V = ((r2 == 0) || ((r2 == 0xffffffff) && (r1 == 0xffffff80)));
    env->PSW_USB_V = env->PSW_USB_V << 31;
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;

    return ret;
}

uint64_t HELPER(dvinit_h_13)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    uint64_t ret;
    int32_t abs_sig_dividend, abs_divisor;

    ret = sextract32(r1, 0, 32);
    ret = ret << 16;
    if (!((r1 & 0x80000000) == (r2 & 0x80000000))) {
        ret |= 0xffff;
    }

    abs_sig_dividend = abs((int32_t)r1) >> 16;
    abs_divisor = abs((int32_t)r2);
    /* calc overflow
       ofv if (a/b >= 0xffff) <=> (a/0xffff >= b) */
    env->PSW_USB_V = (abs_sig_dividend >= abs_divisor) << 31;
    env->PSW_USB_V = env->PSW_USB_V << 31;
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;

    return ret;
}

uint64_t HELPER(dvinit_h_131)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    uint64_t ret = sextract32(r1, 0, 32);

    ret = ret << 16;
    if (!((r1 & 0x80000000) == (r2 & 0x80000000))) {
        ret |= 0xffff;
    }
    /* calc overflow */
    env->PSW_USB_V = ((r2 == 0) || ((r2 == 0xffffffff) && (r1 == 0xffff8000)));
    env->PSW_USB_V = env->PSW_USB_V << 31;
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;

    return ret;
}

uint64_t HELPER(dvadj)(uint64_t r1, uint32_t r2)
{
    int32_t x_sign = (r1 >> 63);
    int32_t q_sign = x_sign ^ (r2 >> 31);
    int32_t eq_pos = x_sign & ((r1 >> 32) == r2);
    int32_t eq_neg = x_sign & ((r1 >> 32) == -r2);
    uint32_t quotient;
    uint64_t remainder;

    if ((q_sign & ~eq_neg) | eq_pos) {
        quotient = (r1 + 1) & 0xffffffff;
    } else {
        quotient = r1 & 0xffffffff;
    }

    if (eq_pos | eq_neg) {
        remainder = 0;
    } else {
        remainder = (r1 & 0xffffffff00000000ull);
    }
    return remainder | quotient;
}

uint64_t HELPER(dvstep)(uint64_t r1, uint32_t r2)
{
    int32_t dividend_sign = extract64(r1, 63, 1);
    int32_t divisor_sign = extract32(r2, 31, 1);
    int32_t quotient_sign = (dividend_sign != divisor_sign);
    int32_t addend, dividend_quotient, remainder;
    int32_t i, temp;

    if (quotient_sign) {
        addend = r2;
    } else {
        addend = -r2;
    }
    dividend_quotient = (int32_t)r1;
    remainder = (int32_t)(r1 >> 32);

    for (i = 0; i < 8; i++) {
        remainder = (remainder << 1) | extract32(dividend_quotient, 31, 1);
        dividend_quotient <<= 1;
        temp = remainder + addend;
        if ((temp < 0) == dividend_sign) {
            remainder = temp;
        }
        if (((temp < 0) == dividend_sign)) {
            dividend_quotient = dividend_quotient | !quotient_sign;
        } else {
            dividend_quotient = dividend_quotient | quotient_sign;
        }
    }
    return ((uint64_t)remainder << 32) | (uint32_t)dividend_quotient;
}

uint64_t HELPER(dvstep_u)(uint64_t r1, uint32_t r2)
{
    int32_t dividend_quotient = extract64(r1, 0, 32);
    int64_t remainder = extract64(r1, 32, 32);
    int32_t i;
    int64_t temp;
    for (i = 0; i < 8; i++) {
        remainder = (remainder << 1) | extract32(dividend_quotient, 31, 1);
        dividend_quotient <<= 1;
        temp = (remainder & 0xffffffff) - r2;
        if (temp >= 0) {
            remainder = temp;
        }
        dividend_quotient = dividend_quotient | !(temp < 0);
    }
    return ((uint64_t)remainder << 32) | (uint32_t)dividend_quotient;
}

uint64_t HELPER(divide)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    int32_t quotient, remainder;
    int32_t dividend = (int32_t)r1;
    int32_t divisor = (int32_t)r2;

    if (divisor == 0) {
        if (dividend >= 0) {
            quotient = 0x7fffffff;
            remainder = 0;
        } else {
            quotient = 0x80000000;
            remainder = 0;
        }
        env->PSW_USB_V = (1 << 31);
    } else if ((divisor == 0xffffffff) && (dividend == 0x80000000)) {
        quotient = 0x7fffffff;
        remainder = 0;
        env->PSW_USB_V = (1 << 31);
    } else {
        remainder = dividend % divisor;
        quotient = (dividend - remainder)/divisor;
        env->PSW_USB_V = 0;
    }
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;
    return ((uint64_t)remainder << 32) | (uint32_t)quotient;
}

uint64_t HELPER(divide_u)(CPUTriCoreState *env, uint32_t r1, uint32_t r2)
{
    uint32_t quotient, remainder;
    uint32_t dividend = r1;
    uint32_t divisor = r2;

    if (divisor == 0) {
        quotient = 0xffffffff;
        remainder = 0;
        env->PSW_USB_V = (1 << 31);
    } else {
        remainder = dividend % divisor;
        quotient = (dividend - remainder)/divisor;
        env->PSW_USB_V = 0;
    }
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;
    return ((uint64_t)remainder << 32) | quotient;
}

uint64_t HELPER(divide64)(CPUTriCoreState *env, uint64_t r1, uint64_t r2)
{
    int64_t quotient, remainder;
    int64_t dividend = (int64_t)r1;
    int64_t divisor = (int64_t)r2;

    if (divisor == 0) {
        if (dividend >= 0) {
            quotient = 0x7fffffffffffffff;
            remainder = 0;
        } else {
            quotient = 0x8000000000000000;
            remainder = 0;
        }
        env->PSW_USB_V = (1 << 31);
    } else if ((divisor == 0xffffffffffffffff) && (dividend == 0x8000000000000000)) {
        quotient = 0x7fffffffffffffff;
        remainder = 0;
        env->PSW_USB_V = (1 << 31);
    } else {
        remainder = dividend % divisor;
        quotient = (dividend - remainder)/divisor;
        env->PSW_USB_V = 0;
    }
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;
    return (uint64_t)quotient;
}

uint64_t HELPER(reminder64)(CPUTriCoreState *env, uint64_t r1, uint64_t r2)
{
    int64_t remainder;
    int64_t dividend = (int64_t)r1;
    int64_t divisor = (int64_t)r2;

    if (divisor == 0) {
        if (dividend >= 0) {
            remainder = 0;
        } else {
            remainder = 0;
        }
        env->PSW_USB_V = (1 << 31);
    } else if ((divisor == 0xffffffffffffffff) && (dividend == 0x8000000000000000)) {
        remainder = 0;
        env->PSW_USB_V = (1 << 31);
    } else {
        remainder = dividend % divisor;
        env->PSW_USB_V = 0;
    }
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;
    return (uint64_t)remainder;
}

uint64_t HELPER(divide64_u)(CPUTriCoreState *env, uint64_t r1, uint64_t r2)
{
    uint64_t quotient, remainder;
    uint64_t dividend = r1;
    uint64_t divisor = r2;

    if (divisor == 0) {
        quotient = 0xffffffffffffffff;
        remainder = 0;
        env->PSW_USB_V = (1 << 31);
    } else {
        remainder = dividend % divisor;
        quotient = (dividend - remainder)/divisor;
        env->PSW_USB_V = 0;
    }
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;
    return (uint64_t)quotient;
}

uint64_t HELPER(reminder64_u)(CPUTriCoreState *env, uint64_t r1, uint64_t r2)
{
    uint64_t remainder;
    uint64_t dividend = r1;
    uint64_t divisor = r2;

    if (divisor == 0) {
        remainder = 0;
        env->PSW_USB_V = (1 << 31);
    } else {
        remainder = dividend % divisor;
        env->PSW_USB_V = 0;
    }
    env->PSW_USB_SV |= env->PSW_USB_V;
    env->PSW_USB_AV = 0;
    return (uint64_t)remainder;
}

uint64_t HELPER(mul_h)(uint32_t arg00, uint32_t arg01,
                      uint32_t arg10, uint32_t arg11, uint32_t n)
{
    uint32_t result0, result1;

    int32_t sc1 = ((arg00 & 0xffff) == 0x8000) &&
                  ((arg10 & 0xffff) == 0x8000) && (n == 1);
    int32_t sc0 = ((arg01 & 0xffff) == 0x8000) &&
                  ((arg11 & 0xffff) == 0x8000) && (n == 1);
    if (sc1) {
        result1 = 0x7fffffff;
    } else {
        result1 = (((uint32_t)(arg00 * arg10)) << n);
    }
    if (sc0) {
        result0 = 0x7fffffff;
    } else {
        result0 = (((uint32_t)(arg01 * arg11)) << n);
    }
    return (((uint64_t)result1 << 32)) | result0;
}

uint64_t HELPER(mulm_h)(uint32_t arg00, uint32_t arg01,
                       uint32_t arg10, uint32_t arg11, uint32_t n)
{
    uint64_t ret;
    int64_t result0, result1;

    int32_t sc1 = ((arg00 & 0xffff) == 0x8000) &&
                  ((arg10 & 0xffff) == 0x8000) && (n == 1);
    int32_t sc0 = ((arg01 & 0xffff) == 0x8000) &&
                  ((arg11 & 0xffff) == 0x8000) && (n == 1);

    if (sc1) {
        result1 = 0x7fffffff;
    } else {
        result1 = (((int32_t)arg00 * (int32_t)arg10) << n);
    }
    if (sc0) {
        result0 = 0x7fffffff;
    } else {
        result0 = (((int32_t)arg01 * (int32_t)arg11) << n);
    }
    ret = (result1 + result0);
    ret = ret << 16;
    return ret;
}
uint32_t HELPER(mulr_h)(uint32_t arg00, uint32_t arg01,
                       uint32_t arg10, uint32_t arg11, uint32_t n)
{
    uint32_t result0, result1;

    int32_t sc1 = ((arg00 & 0xffff) == 0x8000) &&
                  ((arg10 & 0xffff) == 0x8000) && (n == 1);
    int32_t sc0 = ((arg01 & 0xffff) == 0x8000) &&
                  ((arg11 & 0xffff) == 0x8000) && (n == 1);

    if (sc1) {
        result1 = 0x7fffffff;
    } else {
        result1 = ((arg00 * arg10) << n) + 0x8000;
    }
    if (sc0) {
        result0 = 0x7fffffff;
    } else {
        result0 = ((arg01 * arg11) << n) + 0x8000;
    }
    return (result1 & 0xffff0000) | (result0 >> 16);
}

uint32_t HELPER(crc32b)(uint32_t arg0, uint32_t arg1)
{
    uint8_t buf[1] = { arg0 & 0xff };

    return crc32(arg1, buf, 1);
}


uint32_t HELPER(crc32_be)(uint32_t arg0, uint32_t arg1)
{
    uint8_t buf[4];
    stl_be_p(buf, arg0);

    return crc32(arg1, buf, 4);
}

uint32_t HELPER(crc32_le)(uint32_t arg0, uint32_t arg1)
{
    uint8_t buf[4];
    stl_le_p(buf, arg0);

    return crc32(arg1, buf, 4);
}

static uint32_t crc_div(uint32_t crc_in, uint32_t data, uint32_t gen,
                        uint32_t n, uint32_t m)
{
    uint32_t i;

    data = data << n;
    for (i = 0; i < m; i++) {
        if (crc_in & (1u << (n - 1))) {
            crc_in <<= 1;
            if (data & (1u << (m - 1))) {
                crc_in++;
            }
            crc_in ^= gen;
        } else {
            crc_in <<= 1;
            if (data & (1u << (m - 1))) {
                crc_in++;
            }
        }
        data <<= 1;
    }

    return crc_in;
}

uint32_t HELPER(crcn)(uint32_t arg0, uint32_t arg1, uint32_t arg2)
{
    uint32_t crc_out, crc_in;
    uint32_t n = extract32(arg0, 12, 4) + 1;
    uint32_t gen = extract32(arg0, 16, n);
    uint32_t inv = extract32(arg0, 9, 1);
    uint32_t le = extract32(arg0, 8, 1);
    uint32_t m = extract32(arg0, 0, 3) + 1;
    uint32_t data = extract32(arg1, 0, m);
    uint32_t seed = extract32(arg2, 0, n);

    if (le == 1) {
        if (m == 0) {
            data = 0;
        } else {
            data = revbit32(data) >> (32 - m);
        }
    }

    if (inv == 1) {
        seed = ~seed;
    }

    if (m > n) {
        crc_in = (data >> (m - n)) ^ seed;
    } else {
        crc_in = (data << (n - m)) ^ seed;
    }

    crc_out = crc_div(crc_in, data, gen, n, m);

    if (inv) {
        crc_out = ~crc_out;
    }

    return extract32(crc_out, 0, n);
}

uint32_t HELPER(shuffle)(uint32_t arg0, uint32_t arg1)
{
    uint32_t resb;
    uint32_t byte_select;
    uint32_t res = 0;

    byte_select = arg1 & 0x3;
    resb = extract32(arg0, byte_select * 8, 8);
    res |= resb << 0;

    byte_select = (arg1 >> 2) & 0x3;
    resb = extract32(arg0, byte_select * 8, 8);
    res |= resb << 8;

    byte_select = (arg1 >> 4) & 0x3;
    resb = extract32(arg0, byte_select * 8, 8);
    res |= resb << 16;

    byte_select = (arg1 >> 6) & 0x3;
    resb = extract32(arg0, byte_select * 8, 8);
    res |= resb << 24;

    if (arg1 & 0x100) {
        /* Assign the correct nibble position.  */
        res = ((res & 0xf0f0f0f0) >> 4)
          | ((res & 0x0f0f0f0f) << 4);
        /* Assign the correct bit position.  */
        res = ((res & 0x88888888) >> 3)
          | ((res & 0x44444444) >> 1)
          | ((res & 0x22222222) << 1)
          | ((res & 0x11111111) << 3);
    }

    return res;
}

uint64_t HELPER(mulp_b)(uint32_t arg0, uint32_t arg1)
{
    uint64_t res;
    uint64_t tmp;
    tmp=((arg0 & 0xFF) * (arg1 & 0xFF)) & 0xFFFF;
    res=tmp;
    tmp=(((arg0>>8) & 0xFF) * ((arg1>>8) & 0xFF)) & 0xFFFF;
    res|=tmp<<16;
    tmp=(((arg0>>16) & 0xFF) * ((arg1>>16) & 0xFF)) & 0xFFFF;
    res|=tmp<<32;
    tmp=(((arg0>>24) & 0xFF) * ((arg1>>24) & 0xFF)) & 0xFFFF;
    res|=tmp<<48;
    return res;
}

/* context save area (CSA) related helpers */

static int cdc_increment(uint32_t *psw)
{
    if ((*psw & MASK_PSW_CDC) == 0x7f) {
        return 0;
    }

    (*psw)++;
    /* check for overflow */
    int lo = clo32((*psw & MASK_PSW_CDC) << (32 - 7));
    int mask = (1u << (7 - lo)) - 1;
    int count = *psw & mask;
    if (count == 0) {
        (*psw)--;
        return 1;
    }
    return 0;
}

static int cdc_decrement(uint32_t *psw)
{
    if ((*psw & MASK_PSW_CDC) == 0x7f) {
        return 0;
    }
    /* check for underflow */
    int lo = clo32((*psw & MASK_PSW_CDC) << (32 - 7));
    int mask = (1u << (7 - lo)) - 1;
    int count = *psw & mask;
    if (count == 0) {
        return 1;
    }
    (*psw)--;
    return 0;
}

static bool cdc_zero(uint32_t *psw)
{
    int cdc = *psw & MASK_PSW_CDC;
    /* Returns TRUE if PSW.CDC.COUNT == 0 or if PSW.CDC ==
       7'b1111111, otherwise returns FALSE. */
    if (cdc == 0x7f) {
        return true;
    }
    /* find CDC.COUNT */
    int lo = clo32((*psw & MASK_PSW_CDC) << (32 - 7));
    int mask = (1u << (7 - lo)) - 1;
    int count = *psw & mask;
    return count == 0;
}

/* Only aligned TC4 contexts with ordinary RAM and no instrumentation
 * can be copied directly. Probe non-faultingly: MMIO, SRI restrictions,
 * watchpoints and plugin callbacks keep the original word access sequence.
 * Clean/code pages retain word-wise dirty tracking and invalidation. */
static void *context_ram(CPUTriCoreState *env, uint32_t ea,
                         MMUAccessType access_type, uintptr_t retaddr)
{
    void *host;
    int flags;

    if (!tricore_has_feature(env, TRICORE_FEATURE_18) || (ea & 63)) {
        return NULL;
    }
    /*
     * Probe once without applying the clean-page dirty side effect. Any
     * special TLB state retains the original slow word-access sequence,
     * including code invalidation on the first store to a clean page.
     */
    flags = probe_access_flags_nodirty(
        env, ea, 64, access_type, cpu_mmu_index(env_cpu(env), false), true,
        &host, retaddr);
    if (flags || !host) {
        return NULL;
    }
    return host;
}

static void store_context_upper_host(CPUTriCoreState *env, void *host,
                                     uint32_t psw)
{
#if !HOST_BIG_ENDIAN
    const uint32_t context[16] = {
        env->PCXI, psw, env->gpr_a[10], env->gpr_a[11],
        env->gpr_d[8], env->gpr_d[9], env->gpr_d[10], env->gpr_d[11],
        env->gpr_a[12], env->gpr_a[13], env->gpr_a[14], env->gpr_a[15],
        env->gpr_d[12], env->gpr_d[13], env->gpr_d[14], env->gpr_d[15],
    };

    memcpy(host, context, sizeof(context));
#else
    stl_le_p(host, env->PCXI);
    stl_le_p(host + 4, psw);
    stl_le_p(host + 8, env->gpr_a[10]);
    stl_le_p(host + 12, env->gpr_a[11]);
    stl_le_p(host + 16, env->gpr_d[8]);
    stl_le_p(host + 20, env->gpr_d[9]);
    stl_le_p(host + 24, env->gpr_d[10]);
    stl_le_p(host + 28, env->gpr_d[11]);
    stl_le_p(host + 32, env->gpr_a[12]);
    stl_le_p(host + 36, env->gpr_a[13]);
    stl_le_p(host + 40, env->gpr_a[14]);
    stl_le_p(host + 44, env->gpr_a[15]);
    stl_le_p(host + 48, env->gpr_d[12]);
    stl_le_p(host + 52, env->gpr_d[13]);
    stl_le_p(host + 56, env->gpr_d[14]);
    stl_le_p(host + 60, env->gpr_d[15]);
#endif
}

static void store_context_upper_words(CPUTriCoreState *env, uint32_t ea,
                                      uint32_t psw, uintptr_t retaddr)
{
    cpu_stl_le_data_ra(env, ea, env->PCXI, retaddr);
    cpu_stl_le_data_ra(env, ea + 4, psw, retaddr);
    cpu_stl_le_data_ra(env, ea + 8, env->gpr_a[10], retaddr);
    cpu_stl_le_data_ra(env, ea + 12, env->gpr_a[11], retaddr);
    cpu_stl_le_data_ra(env, ea + 16, env->gpr_d[8], retaddr);
    cpu_stl_le_data_ra(env, ea + 20, env->gpr_d[9], retaddr);
    cpu_stl_le_data_ra(env, ea + 24, env->gpr_d[10], retaddr);
    cpu_stl_le_data_ra(env, ea + 28, env->gpr_d[11], retaddr);
    cpu_stl_le_data_ra(env, ea + 32, env->gpr_a[12], retaddr);
    cpu_stl_le_data_ra(env, ea + 36, env->gpr_a[13], retaddr);
    cpu_stl_le_data_ra(env, ea + 40, env->gpr_a[14], retaddr);
    cpu_stl_le_data_ra(env, ea + 44, env->gpr_a[15], retaddr);
    cpu_stl_le_data_ra(env, ea + 48, env->gpr_d[12], retaddr);
    cpu_stl_le_data_ra(env, ea + 52, env->gpr_d[13], retaddr);
    cpu_stl_le_data_ra(env, ea + 56, env->gpr_d[14], retaddr);
    cpu_stl_le_data_ra(env, ea + 60, env->gpr_d[15], retaddr);
}

static void load_context_upper_host(CPUTriCoreState *env, void *host,
                                    uint32_t *new_PCXI, uint32_t *new_PSW)
{
#if !HOST_BIG_ENDIAN
    uint32_t context[16];

    memcpy(context, host, sizeof(context));
    *new_PCXI = context[0];
    *new_PSW = context[1];
    env->gpr_a[10] = context[2];
    env->gpr_a[11] = context[3];
    env->gpr_d[8] = context[4];
    env->gpr_d[9] = context[5];
    env->gpr_d[10] = context[6];
    env->gpr_d[11] = context[7];
    env->gpr_a[12] = context[8];
    env->gpr_a[13] = context[9];
    env->gpr_a[14] = context[10];
    env->gpr_a[15] = context[11];
    env->gpr_d[12] = context[12];
    env->gpr_d[13] = context[13];
    env->gpr_d[14] = context[14];
    env->gpr_d[15] = context[15];
#else
    *new_PCXI = ldl_le_p(host);
    *new_PSW = ldl_le_p(host + 4);
    env->gpr_a[10] = ldl_le_p(host + 8);
    env->gpr_a[11] = ldl_le_p(host + 12);
    env->gpr_d[8] = ldl_le_p(host + 16);
    env->gpr_d[9] = ldl_le_p(host + 20);
    env->gpr_d[10] = ldl_le_p(host + 24);
    env->gpr_d[11] = ldl_le_p(host + 28);
    env->gpr_a[12] = ldl_le_p(host + 32);
    env->gpr_a[13] = ldl_le_p(host + 36);
    env->gpr_a[14] = ldl_le_p(host + 40);
    env->gpr_a[15] = ldl_le_p(host + 44);
    env->gpr_d[12] = ldl_le_p(host + 48);
    env->gpr_d[13] = ldl_le_p(host + 52);
    env->gpr_d[14] = ldl_le_p(host + 56);
    env->gpr_d[15] = ldl_le_p(host + 60);
#endif
}

static void save_context_upper_host(CPUTriCoreState *env, void *host)
{
    uint32_t psw = psw_read(env);
    uint32_t saved_psw = psw;

    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        saved_psw = (psw & ~(MASK_PSW_PRS | MASK_PSW_PRS2)) |
                    ((env->PPRS & 3) << 12) | ((env->PPRS & 4) << 13);
    }
    store_context_upper_host(env, host, saved_psw);
    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        env->PPRS = extract32(psw, 12, 2) | (extract32(psw, 15, 1) << 2);
    }
}

static void store_context_upper(CPUTriCoreState *env, uint32_t ea, uint32_t psw,
                                uintptr_t retaddr)
{
    void *host = context_ram(env, ea, MMU_DATA_STORE, retaddr);

    if (host) {
        store_context_upper_host(env, host, psw);
        return;
    }
    store_context_upper_words(env, ea, psw, retaddr);
}

static void tricore_store_context_upper(CPUTriCoreState *env, uint32_t ea,
                                        uintptr_t retaddr)
{
    /* STUCX stores the current PSW and does not update PPRS. */
    store_context_upper(env, ea, psw_read(env), retaddr);
}

void tricore_save_context_upper(CPUTriCoreState *env, uint32_t ea,
                                uintptr_t retaddr)
{
    void *host = context_ram(env, ea, MMU_DATA_STORE, retaddr);

    if (host) {
        save_context_upper_host(env, host);
        return;
    }

    uint32_t psw = psw_read(env);
    uint32_t saved_psw = psw;

    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        saved_psw = (psw & ~(MASK_PSW_PRS | MASK_PSW_PRS2)) |
                    ((env->PPRS & 3) << 12) | ((env->PPRS & 4) << 13);
    }
    store_context_upper_words(env, ea, saved_psw, retaddr);
    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        env->PPRS = extract32(psw, 12, 2) | (extract32(psw, 15, 1) << 2);
    }
}

static void tricore_store_context_lower(CPUTriCoreState *env, uint32_t ea,
                                        uintptr_t retaddr)
{
    void *host = context_ram(env, ea, MMU_DATA_STORE, retaddr);

    if (host) {
#if !HOST_BIG_ENDIAN
        const uint32_t context[16] = {
            env->PCXI, env->gpr_a[11], env->gpr_a[2], env->gpr_a[3],
            env->gpr_d[0], env->gpr_d[1], env->gpr_d[2], env->gpr_d[3],
            env->gpr_a[4], env->gpr_a[5], env->gpr_a[6], env->gpr_a[7],
            env->gpr_d[4], env->gpr_d[5], env->gpr_d[6], env->gpr_d[7],
        };

        memcpy(host, context, sizeof(context));
#else
        stl_le_p(host, env->PCXI);
        stl_le_p(host + 4, env->gpr_a[11]);
        stl_le_p(host + 8, env->gpr_a[2]);
        stl_le_p(host + 12, env->gpr_a[3]);
        stl_le_p(host + 16, env->gpr_d[0]);
        stl_le_p(host + 20, env->gpr_d[1]);
        stl_le_p(host + 24, env->gpr_d[2]);
        stl_le_p(host + 28, env->gpr_d[3]);
        stl_le_p(host + 32, env->gpr_a[4]);
        stl_le_p(host + 36, env->gpr_a[5]);
        stl_le_p(host + 40, env->gpr_a[6]);
        stl_le_p(host + 44, env->gpr_a[7]);
        stl_le_p(host + 48, env->gpr_d[4]);
        stl_le_p(host + 52, env->gpr_d[5]);
        stl_le_p(host + 56, env->gpr_d[6]);
        stl_le_p(host + 60, env->gpr_d[7]);
#endif
        return;
    }
    cpu_stl_le_data_ra(env, ea, env->PCXI, retaddr);
    cpu_stl_le_data_ra(env, ea + 4, env->gpr_a[11], retaddr);
    cpu_stl_le_data_ra(env, ea + 8, env->gpr_a[2], retaddr);
    cpu_stl_le_data_ra(env, ea + 12, env->gpr_a[3], retaddr);
    cpu_stl_le_data_ra(env, ea + 16, env->gpr_d[0], retaddr);
    cpu_stl_le_data_ra(env, ea + 20, env->gpr_d[1], retaddr);
    cpu_stl_le_data_ra(env, ea + 24, env->gpr_d[2], retaddr);
    cpu_stl_le_data_ra(env, ea + 28, env->gpr_d[3], retaddr);
    cpu_stl_le_data_ra(env, ea + 32, env->gpr_a[4], retaddr);
    cpu_stl_le_data_ra(env, ea + 36, env->gpr_a[5], retaddr);
    cpu_stl_le_data_ra(env, ea + 40, env->gpr_a[6], retaddr);
    cpu_stl_le_data_ra(env, ea + 44, env->gpr_a[7], retaddr);
    cpu_stl_le_data_ra(env, ea + 48, env->gpr_d[4], retaddr);
    cpu_stl_le_data_ra(env, ea + 52, env->gpr_d[5], retaddr);
    cpu_stl_le_data_ra(env, ea + 56, env->gpr_d[6], retaddr);
    cpu_stl_le_data_ra(env, ea + 60, env->gpr_d[7], retaddr);
}

static void tricore_load_context_upper(CPUTriCoreState *env, uint32_t ea,
                                       uint32_t *new_PCXI, uint32_t *new_PSW,
                                       uintptr_t retaddr)
{
    void *host = context_ram(env, ea, MMU_DATA_LOAD, retaddr);

    if (host) {
        load_context_upper_host(env, host, new_PCXI, new_PSW);
        return;
    }
    *new_PCXI = cpu_ldl_le_data_ra(env, ea, retaddr);
    *new_PSW = cpu_ldl_le_data_ra(env, ea + 4, retaddr);
    env->gpr_a[10] = cpu_ldl_le_data_ra(env, ea + 8, retaddr);
    env->gpr_a[11] = cpu_ldl_le_data_ra(env, ea + 12, retaddr);
    env->gpr_d[8]  = cpu_ldl_le_data_ra(env, ea + 16, retaddr);
    env->gpr_d[9]  = cpu_ldl_le_data_ra(env, ea + 20, retaddr);
    env->gpr_d[10] = cpu_ldl_le_data_ra(env, ea + 24, retaddr);
    env->gpr_d[11] = cpu_ldl_le_data_ra(env, ea + 28, retaddr);
    env->gpr_a[12] = cpu_ldl_le_data_ra(env, ea + 32, retaddr);
    env->gpr_a[13] = cpu_ldl_le_data_ra(env, ea + 36, retaddr);
    env->gpr_a[14] = cpu_ldl_le_data_ra(env, ea + 40, retaddr);
    env->gpr_a[15] = cpu_ldl_le_data_ra(env, ea + 44, retaddr);
    env->gpr_d[12] = cpu_ldl_le_data_ra(env, ea + 48, retaddr);
    env->gpr_d[13] = cpu_ldl_le_data_ra(env, ea + 52, retaddr);
    env->gpr_d[14] = cpu_ldl_le_data_ra(env, ea + 56, retaddr);
    env->gpr_d[15] = cpu_ldl_le_data_ra(env, ea + 60, retaddr);
}

static void tricore_load_context_lower(CPUTriCoreState *env, uint32_t ea,
                                       uint32_t *ra, uint32_t *pcxi,
                                       uintptr_t retaddr)
{
    void *host = context_ram(env, ea, MMU_DATA_LOAD, retaddr);

    if (host) {
#if !HOST_BIG_ENDIAN
        uint32_t context[16];

        memcpy(context, host, sizeof(context));
        *pcxi = context[0];
        *ra = context[1];
        env->gpr_a[2] = context[2];
        env->gpr_a[3] = context[3];
        env->gpr_d[0] = context[4];
        env->gpr_d[1] = context[5];
        env->gpr_d[2] = context[6];
        env->gpr_d[3] = context[7];
        env->gpr_a[4] = context[8];
        env->gpr_a[5] = context[9];
        env->gpr_a[6] = context[10];
        env->gpr_a[7] = context[11];
        env->gpr_d[4] = context[12];
        env->gpr_d[5] = context[13];
        env->gpr_d[6] = context[14];
        env->gpr_d[7] = context[15];
#else
        *pcxi = ldl_le_p(host);
        *ra = ldl_le_p(host + 4);
        env->gpr_a[2] = ldl_le_p(host + 8);
        env->gpr_a[3] = ldl_le_p(host + 12);
        env->gpr_d[0] = ldl_le_p(host + 16);
        env->gpr_d[1] = ldl_le_p(host + 20);
        env->gpr_d[2] = ldl_le_p(host + 24);
        env->gpr_d[3] = ldl_le_p(host + 28);
        env->gpr_a[4] = ldl_le_p(host + 32);
        env->gpr_a[5] = ldl_le_p(host + 36);
        env->gpr_a[6] = ldl_le_p(host + 40);
        env->gpr_a[7] = ldl_le_p(host + 44);
        env->gpr_d[4] = ldl_le_p(host + 48);
        env->gpr_d[5] = ldl_le_p(host + 52);
        env->gpr_d[6] = ldl_le_p(host + 56);
        env->gpr_d[7] = ldl_le_p(host + 60);
#endif
        return;
    }
    *pcxi = cpu_ldl_le_data_ra(env, ea, retaddr);
    *ra = cpu_ldl_le_data_ra(env, ea + 4, retaddr);
    env->gpr_a[2] = cpu_ldl_le_data_ra(env, ea + 8, retaddr);
    env->gpr_a[3] = cpu_ldl_le_data_ra(env, ea + 12, retaddr);
    env->gpr_d[0] = cpu_ldl_le_data_ra(env, ea + 16, retaddr);
    env->gpr_d[1] = cpu_ldl_le_data_ra(env, ea + 20, retaddr);
    env->gpr_d[2] = cpu_ldl_le_data_ra(env, ea + 24, retaddr);
    env->gpr_d[3] = cpu_ldl_le_data_ra(env, ea + 28, retaddr);
    env->gpr_a[4] = cpu_ldl_le_data_ra(env, ea + 32, retaddr);
    env->gpr_a[5] = cpu_ldl_le_data_ra(env, ea + 36, retaddr);
    env->gpr_a[6] = cpu_ldl_le_data_ra(env, ea + 40, retaddr);
    env->gpr_a[7] = cpu_ldl_le_data_ra(env, ea + 44, retaddr);
    env->gpr_d[4] = cpu_ldl_le_data_ra(env, ea + 48, retaddr);
    env->gpr_d[5] = cpu_ldl_le_data_ra(env, ea + 52, retaddr);
    env->gpr_d[6] = cpu_ldl_le_data_ra(env, ea + 56, retaddr);
    env->gpr_d[7] = cpu_ldl_le_data_ra(env, ea + 60, retaddr);
}

void HELPER(call)(CPUTriCoreState *env, uint32_t next_pc, uint32_t target_pc)
{
    uint32_t tmp_FCX;
    uint32_t ea;
    uint32_t new_FCX;
    uint32_t psw;
    uint32_t normalized_target = target_pc & ~1u;

    if (unlikely(call_trace_target_count)) {
        for (unsigned i = 0; i < call_trace_target_count; i++) {
            if (normalized_target == call_trace_targets[i] ||
                (normalized_target ^ call_trace_targets[i]) == 0x20000000) {
                fprintf(stderr, "CALLTRACE cpu=%u caller_pc=%08x next_pc=%08x"
                        " target=%08x a10=%08x a15=%08x virt_ns=%"PRId64"\n",
                        env_cpu(env)->cpu_index, env->PC, next_pc,
                        normalized_target, env->gpr_a[10], env->gpr_a[15],
                        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
                break;
            }
        }
    }

    /* CALL first needs only CDE/CDC control bits. The unchanged upper-CSA
     * save below materializes current USB after setting CDE and before
     * storing the old CDC. Trap entries retain their own full PSW save. */
    psw = tricore_has_feature(env, TRICORE_FEATURE_18) ?
          env->PSW : psw_read(env);
    /* if (FCX == 0) trap(FCU); */
    if (env->FCX == 0) {
        /* FCU trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCU, GETPC());
    }
    /* if (PSW.CDE) then if (cdc_increment()) then trap(CDO); */
    if (psw & MASK_PSW_CDE) {
        if (cdc_increment(&psw)) {
            /* CDO trap */
            tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CDO, GETPC());
        }
    }
    /* PSW.CDE = 1;*/
    psw |= MASK_PSW_CDE;
    /*
     * we need to save PSW.CDE and not PSW.CDC into the CSAs. psw already
     * contains the CDC from cdc_increment(), so we cannot call psw_write()
     * here.
     */
    env->PSW |= MASK_PSW_CDE;

    /* tmp_FCX = FCX; */
    tmp_FCX = env->FCX;
    /* EA = {FCX.FCXS, 6'b0, FCX.FCXO, 6'b0}; */
    ea = ((env->FCX & MASK_FCX_FCXS) << 12) +
         ((env->FCX & MASK_FCX_FCXO) << 6);
    /* new_FCX = M(EA, word); */
    env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
    void *host = context_ram(env, ea, MMU_DATA_STORE, GETPC());
    if (host) {
        new_FCX = ldl_le_p(host);
    } else {
        new_FCX = cpu_ldl_le_data_ra(env, ea, GETPC());
    }
    /* M(EA, 16 * word) = {PCXI, PSW, A[10], A[11], D[8], D[9], D[10], D[11],
                           A[12], A[13], A[14], A[15], D[12], D[13], D[14],
                           D[15]}; */
    if (host) {
        save_context_upper_host(env, host);
    } else {
        tricore_save_context_upper(env, ea, GETPC());
    }
    env->csa_access = false;

    /* PCXI.PCPN = ICR.CCPN; */
    pcxi_set_pcpn(env, icr_get_ccpn(env));
    /* PCXI.PIE = ICR.IE; */
    pcxi_set_pie(env, icr_get_ie(env));
    /* PCXI.UL = 1; */
    pcxi_set_ul(env, 1);

    /* PCXI[19: 0] = FCX[19: 0]; */
    env->PCXI = (env->PCXI & 0xfff00000) + (env->FCX & 0xfffff);
    /* FCX[19: 0] = new_FCX[19: 0]; */
    env->FCX = (env->FCX & 0xfff00000) + (new_FCX & 0xfffff);
    /* A[11] = next_pc[31: 0]; */
    env->gpr_a[11] = next_pc;

    /* The call completes before FCD, including the destination and PSW. */
    /* Only CDE/CDC change here. FPU_RM and protection attributes remain
     * unchanged; the lazy USB fields remain authoritative. */
    env->PSW = psw;
    env->PC = target_pc & ~1u;
    /* if (tmp_FCX == LCX) trap(FCD);*/
    if (tmp_FCX == env->LCX) {
        /* FCD trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCD, 0);
    }
}

void HELPER(ret)(CPUTriCoreState *env)
{
    uint32_t ea;
    uint32_t new_PCXI;
    uint32_t new_PSW, psw;

    /* TC1.8 RET uses only current CDE/CDC and PSW[25:24]. USB comes
     * entirely from the upper CSA below. Keep the current lazy USB cache
     * intact: any trap still materializes it when saving the trap context.
     * No permission, PSW write, context access or fault check is skipped. */
    psw = tricore_has_feature(env, TRICORE_FEATURE_18) ?
          env->PSW : psw_read(env);
     /* if (PSW.CDE) then if (cdc_decrement()) then trap(CDU);*/
    if (psw & MASK_PSW_CDE) {
        if (cdc_decrement(&psw)) {
            /* CDU trap */
            tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CDU, GETPC());
        }
    }
    /*   if (PCXI[19: 0] == 0) then trap(CSU); */
    if ((env->PCXI & 0xfffff) == 0) {
        /* CSU trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CSU, GETPC());
    }
    /* if (PCXI.UL == 0) then trap(CTYP); */
    if (pcxi_get_ul(env) == 0) {
        /* CTYP trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CTYP, GETPC());
    }
    /* PC = {A11 [31: 1], 1鈥檅0}; */
    env->PC = env->gpr_a[11] & 0xfffffffe;

    /* EA = {PCXI.PCXS, 6'b0, PCXI.PCXO, 6'b0}; */
    ea = (pcxi_get_pcxs(env) << 28) |
         (pcxi_get_pcxo(env) << 6);
    /* {new_PCXI, new_PSW, A[10], A[11], D[8], D[9], D[10], D[11], A[12],
        A[13], A[14], A[15], D[12], D[13], D[14], D[15]} = M(EA, 16 * word); */
    env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
    void *host = ret_context_rw ?
        context_ram(env, ea, MMU_DATA_STORE, GETPC()) : NULL;
    if (host) {
        load_context_upper_host(env, host, &new_PCXI, &new_PSW);
        stl_le_p(host, env->FCX);
    } else {
        tricore_load_context_upper(env, ea, &new_PCXI, &new_PSW, GETPC());
        /* M(EA, word) = FCX; */
        cpu_stl_le_data_ra(env, ea, env->FCX, GETPC());
    }
    env->csa_access = false;
    /* FCX[19: 0] = PCXI[19: 0]; */
    env->FCX = (env->FCX & 0xfff00000) + (env->PCXI & 0x000fffff);
    /* PCXI = new_PCXI; */
    env->PCXI = new_PCXI;

    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        /* PSW = {csa_PSW[31:26], PSW[25:24], csa_PSW[23:16], PPRS[2], csa_PSW[14], PPRS[1:0], csa_PSW[11:0]}; */
        psw_write(env, (new_PSW & 0xFCFF4FFF) | (psw & (0x3000000)) |
                           (tricore_field_get(env->PPRS, 0x4) << 15) |
                           (tricore_field_get(env->PPRS, 0x3) << 12));
        /* PPRS = {csa_PSW.PRS[2], csa_PSW.PRS[1:0]}; */
        env->PPRS = (tricore_field_get(new_PSW, MASK_PSW_PRS2) << 2) |
                    tricore_field_get(new_PSW, MASK_PSW_PRS);
    } else if (tricore_has_feature(env, TRICORE_FEATURE_131)) {
        /* PSW = {new_PSW[31:26], PSW[25:24], new_PSW[23:0]}; */
        psw_write(env, (new_PSW & ~(0x3000000)) + (psw & (0x3000000)));
    } else { /* TRICORE_FEATURE_13 only */
        /* PSW = new_PSW */
        psw_write(env, new_PSW);
    }
}

void HELPER(bisr)(CPUTriCoreState *env, uint32_t const9, uint32_t next_pc)
{
    uint32_t tmp_FCX;
    uint32_t ea;
    uint32_t new_FCX;

    if (env->FCX == 0) {
        /* FCU trap */
       tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCU, GETPC());
    }

    tmp_FCX = env->FCX;
    ea = ((env->FCX & 0xf0000) << 12) + ((env->FCX & 0xffff) << 6);

    /* new_FCX = M(EA, word); */
    env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
    new_FCX = cpu_ldl_le_data_ra(env, ea, GETPC());
    /* M(EA, 16 * word) = {PCXI, A[11], A[2], A[3], D[0], D[1], D[2], D[3], A[4]
                           , A[5], A[6], A[7], D[4], D[5], D[6], D[7]}; */
    tricore_store_context_lower(env, ea, GETPC());
    env->csa_access = false;


    /* PCXI.PCPN = ICR.CCPN */
    pcxi_set_pcpn(env, icr_get_ccpn(env));
    /* PCXI.PIE  = ICR.IE */
    pcxi_set_pie(env, icr_get_ie(env));
    /* PCXI.UL = 0 */
    pcxi_set_ul(env, 0);

    /* PCXI[19: 0] = FCX[19: 0] */
    env->PCXI = (env->PCXI & 0xfff00000) + (env->FCX & 0xfffff);
    /* FXC[19: 0] = new_FCX[19: 0] */
    env->FCX = (env->FCX & 0xfff00000) + (new_FCX & 0xfffff);

    /* ICR.IE = 1 */
    icr_set_ie(env, 1);

    icr_set_ccpn(env, const9);

    if (tmp_FCX == env->LCX) {
        /* FCD trap */
        env->PC = next_pc;
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCD, 0);
    }
}

void HELPER(rfe)(CPUTriCoreState *env)
{
    uint32_t task_return_frame = env->PCXI & 0xfffff;
    tricore_diagnostic_irq_rt_boundary(env, false);
    uint32_t ea;
    uint32_t new_PCXI;
    uint32_t new_PSW;
    /* if (PCXI[19: 0] == 0) then trap(CSU); */
    if ((env->PCXI & 0xfffff) == 0) {
        /* raise csu trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CSU, GETPC());
    }
    /* if (PCXI.UL == 0) then trap(CTYP); */
    if (pcxi_get_ul(env) == 0) {
        /* raise CTYP trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CTYP, GETPC());
    }
    /* if (!cdc_zero() AND PSW.CDE) then trap(NEST); */
    if (!cdc_zero(&(env->PSW)) && (env->PSW & MASK_PSW_CDE)) {
        /* raise NEST trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_NEST, GETPC());
    }
    env->PC = env->gpr_a[11] & ~0x1;
    /* ICR.IE = PCXI.PIE; */
    icr_set_ie(env, pcxi_get_pie(env));

    /* ICR.CCPN = PCXI.PCPN; */
    icr_set_ccpn(env, pcxi_get_pcpn(env));

    /*EA = {PCXI.PCXS, 6'b0, PCXI.PCXO, 6'b0};*/
    ea = (pcxi_get_pcxs(env) << 28) |
         (pcxi_get_pcxo(env) << 6);

    /*{new_PCXI, PSW, A[10], A[11], D[8], D[9], D[10], D[11], A[12],
      A[13], A[14], A[15], D[12], D[13], D[14], D[15]} = M(EA, 16 * word); */
    env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
    tricore_load_context_upper(env, ea, &new_PCXI, &new_PSW, GETPC());
    /* M(EA, word) = FCX;*/
    cpu_stl_le_data_ra(env, ea, env->FCX, GETPC());
    env->csa_access = false;
    /* FCX[19: 0] = PCXI[19: 0]; */
    env->FCX = (env->FCX & 0xfff00000) + (env->PCXI & 0x000fffff);
    /* PCXI = new_PCXI; */
    env->PCXI = new_PCXI;
    /* write psw */
    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        /* PSW = {csa_PSW[31:16], PPRS[2], csa_PSW[14], PPRS[1:0],
         * csa_PSW[11:0]}; */
        psw_write(env, (new_PSW & 0xFFFF4FFF) |
                           (tricore_field_get(env->PPRS, 0x4) << 15) |
                           (tricore_field_get(env->PPRS, 0x3) << 12));
        /* PPRS = {csa_PSW.PRS[2], csa_PSW.PRS[1:0]}; */
        env->PPRS = (tricore_field_get(new_PSW, MASK_PSW_PRS2) << 2) |
                    tricore_field_get(new_PSW, MASK_PSW_PRS);
    } else {
        psw_write(env, new_PSW);
    }
    tricore_task_exception_return(env, task_return_frame);
}

void HELPER(rfh)(CPUTriCoreState *env)
{
    uint32_t ea;
    uint32_t new_PCXI;
    uint32_t new_PSW;

    /* if (VCON1.CVMN != 0) then trap(PRIV); */
    /* if (VCON2.VMN == 0) then trap(OPD) */
    /* if (PCXI[19:0] == 0) then trap(CSU); */
    if ((env->PCXI & 0xfffff) == 0) {
        /* raise csu trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CSU, GETPC());
    }
    /* if (PCXI.UL == 0) then trap(CTYP); */
    if (pcxi_get_ul(env) == 0) {
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CTYP, GETPC());
    }
    /* if (!cdc_zero() AND PSW.CDE) then trap(NEST); */
    if (!cdc_zero(&(env->PSW)) && (env->PSW & MASK_PSW_CDE)) {
        /* raise NEST trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_NEST, GETPC());
    }
    /* new_PC = {A[11] [31:1], 1'b0}; */
    env->PC = env->gpr_a[11] & ~0x1;
    /* HRHV.ICR.IE = PCXI.PIE; */
    /* HRHV.ICR.CCPN = PCXI.PCPN; */
    /* EA = {PCXI.PCXS, 6'b0, PCXI.PCXO, 6'b0}; */
    ea = (pcxi_get_pcxs(env) << 28) |
        (pcxi_get_pcxo(env) << 6);
    /* {new_PCXI, csa_PSW, A[10], A[11], D[8], D[9], D[10], D[11], A[12], A[13], A[14], A[15], D[12], D[13], D[14], D[15]} = M(EA, 16-word); */
    env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
    tricore_load_context_upper(env, ea, &new_PCXI, &new_PSW, GETPC());
    /* M(EA, word) = HRHV.FCX; */
    cpu_stl_le_data_ra(env, ea, env->FCX, GETPC());
    env->csa_access = false;
    /* HRHV.FCX[19:0] = PCXI[19:0]; */
    env->FCX = (env->PCXI & 0xfff00000) + (env->PCXI & 0x000fffff);
    /* PCXI = new_PCXI; */
    env->PCXI = new_PCXI;
    /* PSW = {csa_PSW[31:16], PPRS[2], csa_PSW[14], PPRS[1:0], csa_PSW[11:0]}; */
    psw_write(env, (new_PSW & 0xFFFF4FFF) |
                       (tricore_field_get(env->PPRS, 0x4) << 15) |
                       (tricore_field_get(env->PPRS, 0x3) << 12));
    /* PPRS = {csa_PSW.PRS[2], csa_PSW.PRS[1:0]}; */
    env->PPRS = (tricore_field_get(new_PSW, MASK_PSW_PRS2) << 2) |
                tricore_field_get(new_PSW, MASK_PSW_PRS);
    /* VCON1.CVMN = VCON2.VMN */
    /* HRHV MPU now acting as Level 2 MPU using VCON2.L2_PRS
    if (VCON1.CVMN == 1)
        Current hardware resource = HRA
    else
        Current hardware resource = HRB */
}

void HELPER(wait)(CPUTriCoreState *env)
{
    CPUState *cs = env_cpu(env);

    if (cpu_has_work(cs)) {
        /* Don't bother to go into our "low power state" if
         * we would just wake up immediately.
         */
        return;
    }

    cs->exception_index = EXCP_HLT;
    cs->halted = 1;
    cpu_loop_exit(cs);
}

void HELPER(rfm)(CPUTriCoreState *env)
{
    env->PC = (env->gpr_a[11] & ~0x1);
    /* ICR.IE = PCXI.PIE; */
    icr_set_ie(env, pcxi_get_pie(env));
    /* ICR.CCPN = PCXI.PCPN; */
    icr_set_ccpn(env, pcxi_get_pcpn(env));

    /* {PCXI, PSW, A[10], A[11]} = M(DCX, 4 * word); */
    env->PCXI = cpu_ldl_le_data_ra(env, env->DCX, GETPC());
    psw_write(env, cpu_ldl_le_data_ra(env, env->DCX + 4, GETPC()));
    env->gpr_a[10] = cpu_ldl_le_data_ra(env, env->DCX + 8, GETPC());
    env->gpr_a[11] = cpu_ldl_le_data_ra(env, env->DCX + 12, GETPC());

    if (tricore_has_feature(env, TRICORE_FEATURE_131)) {
        env->DBGTCR = 0;
    }
}

void HELPER(ldlcx)(CPUTriCoreState *env, uint32_t ea)
{
    uint32_t dummy;
    tricore_data_check(env, ea, 64, 64, TRICORE_MPU_READ, GETPC());
    /* insn doesn't load PCXI and RA */
    tricore_load_context_lower(env, ea, &dummy, &dummy, GETPC());
}

void HELPER(lducx)(CPUTriCoreState *env, uint32_t ea)
{
    uint32_t dummy;
    tricore_data_check(env, ea, 64, 64, TRICORE_MPU_READ, GETPC());
    /* insn doesn't load PCXI and PSW */
    tricore_load_context_upper(env, ea, &dummy, &dummy, GETPC());
}

void HELPER(stlcx)(CPUTriCoreState *env, uint32_t ea)
{
    tricore_data_check(env, ea, 64, 64, TRICORE_MPU_WRITE, GETPC());
    tricore_store_context_lower(env, ea, GETPC());
}

void HELPER(stucx)(CPUTriCoreState *env, uint32_t ea)
{
    tricore_data_check(env, ea, 64, 64, TRICORE_MPU_WRITE, GETPC());
    tricore_store_context_upper(env, ea, GETPC());
}

void HELPER(svlcx)(CPUTriCoreState *env, uint32_t next_pc)
{
    uint32_t tmp_FCX;
    uint32_t ea;
    uint32_t new_FCX;

    if (env->FCX == 0) {
        /* FCU trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCU, GETPC());
    }
    /* tmp_FCX = FCX; */
    tmp_FCX = env->FCX;
    /* EA = {FCX.FCXS, 6'b0, FCX.FCXO, 6'b0}; */
    ea = ((env->FCX & MASK_FCX_FCXS) << 12) +
         ((env->FCX & MASK_FCX_FCXO) << 6);
    /* new_FCX = M(EA, word); */
    env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
    new_FCX = cpu_ldl_le_data_ra(env, ea, GETPC());
    /* M(EA, 16 * word) = {PCXI, PSW, A[10], A[11], D[8], D[9], D[10], D[11],
                           A[12], A[13], A[14], A[15], D[12], D[13], D[14],
                           D[15]}; */
    tricore_store_context_lower(env, ea, GETPC());
    env->csa_access = false;

    /* PCXI.PCPN = ICR.CCPN; */
    pcxi_set_pcpn(env, icr_get_ccpn(env));

    /* PCXI.PIE = ICR.IE; */
    pcxi_set_pie(env, icr_get_ie(env));

    /* PCXI.UL = 0; */
    pcxi_set_ul(env, 0);

    /* PCXI[19: 0] = FCX[19: 0]; */
    env->PCXI = (env->PCXI & 0xfff00000) + (env->FCX & 0xfffff);
    /* FCX[19: 0] = new_FCX[19: 0]; */
    env->FCX = (env->FCX & 0xfff00000) + (new_FCX & 0xfffff);

    /* if (tmp_FCX == LCX) trap(FCD);*/
    if (tmp_FCX == env->LCX) {
        /* FCD trap */
        env->PC = next_pc;
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCD, 0);
    }
}

void HELPER(svucx)(CPUTriCoreState *env)
{
    uint32_t tmp_FCX;
    uint32_t ea;
    uint32_t new_FCX;

    if (env->FCX == 0) {
        /* FCU trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCU, GETPC());
    }
    /* tmp_FCX = FCX; */
    tmp_FCX = env->FCX;
    /* EA = {FCX.FCXS, 6'b0, FCX.FCXO, 6'b0}; */
    ea = ((env->FCX & MASK_FCX_FCXS) << 12) +
         ((env->FCX & MASK_FCX_FCXO) << 6);
    /* new_FCX = M(EA, word); */
    env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
    new_FCX = cpu_ldl_le_data_ra(env, ea, GETPC());
    /* M(EA, 16 * word) = {PCXI, PSW, A[10], A[11], D[8], D[9], D[10], D[11],
                           A[12], A[13], A[14], A[15], D[12], D[13], D[14],
                           D[15]}; */
    tricore_store_context_upper(env, ea, GETPC());
    env->csa_access = false;

    /* PCXI.PCPN = ICR.CCPN; */
    pcxi_set_pcpn(env, icr_get_ccpn(env));

    /* PCXI.PIE = ICR.IE; */
    pcxi_set_pie(env, icr_get_ie(env));

    /* PCXI.UL = 1; */
    pcxi_set_ul(env, 1);

    /* PCXI[19: 0] = FCX[19: 0]; */
    env->PCXI = (env->PCXI & 0xfff00000) + (env->FCX & 0xfffff);
    /* FCX[19: 0] = new_FCX[19: 0]; */
    env->FCX = (env->FCX & 0xfff00000) + (new_FCX & 0xfffff);

    /* if (tmp_FCX == LCX) trap(FCD);*/
    if (tmp_FCX == env->LCX) {
        /* FCD trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCD, GETPC());
    }
}

void HELPER(rslcx)(CPUTriCoreState *env)
{
    uint32_t ea;
    uint32_t new_PCXI;
    /*   if (PCXI[19: 0] == 0) then trap(CSU); */
    if ((env->PCXI & 0xfffff) == 0) {
        /* CSU trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CSU, GETPC());
    }
    /* if (PCXI.UL == 1) then trap(CTYP); */
    if (pcxi_get_ul(env) == 1) {
        /* CTYP trap */
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_CTYP, GETPC());
    }
    /* EA = {PCXI.PCXS, 6'b0, PCXI.PCXO, 6'b0}; */
    /* EA = {PCXI.PCXS, 6'b0, PCXI.PCXO, 6'b0}; */
    ea = (pcxi_get_pcxs(env) << 28) |
         (pcxi_get_pcxo(env) << 6);

    /* {new_PCXI, A[11], A[10], A[11], D[8], D[9], D[10], D[11], A[12],
        A[13], A[14], A[15], D[12], D[13], D[14], D[15]} = M(EA, 16 * word); */
    env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
    tricore_load_context_lower(env, ea, &env->gpr_a[11], &new_PCXI, GETPC());
    /* M(EA, word) = FCX; */
    cpu_stl_le_data_ra(env, ea, env->FCX, GETPC());
    /* M(EA, word) = FCX; */
    cpu_stl_le_data_ra(env, ea, env->FCX, GETPC());
    env->csa_access = false;
    /* FCX[19: 0] = PCXI[19: 0]; */
    env->FCX = (env->FCX & 0xfff00000) + (env->PCXI & 0x000fffff);
    /* PCXI = new_PCXI; */
    env->PCXI = new_PCXI;
}

void HELPER(psw_write)(CPUTriCoreState *env, uint32_t arg)
{
    psw_write(env, arg);
}

uint32_t HELPER(psw_read)(CPUTriCoreState *env)
{
    return psw_read(env);
}

void HELPER(idle_halt)(CPUTriCoreState *env)
{
    CPUState *cs = env_cpu(env);

    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

void HELPER(diagnostic_slice_check)(CPUTriCoreState *env, uint32_t pc)
{
    CPUState *cs = env_cpu(env);

    env->diagnostic_slice_steps = env->diagnostic_slice_reload;
    if (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) >=
        env->diagnostic_slice_deadline) {
        env->PC = pc;
        cs->exception_index = EXCP_YIELD;
        cpu_loop_exit(cs);
    }
}

void HELPER(store_forensics)(CPUTriCoreState *env, uint32_t addr, uint32_t pc, uint32_t size)
{
    if ((addr >> 28) != 7 && !((addr >> 28) == 13 && env_cpu(env)->cpu_index == 0)) {
        return;
    }
    uint32_t value = cpu_ldl_le_data_ra(env, 0x7001a9e8, 0);
    if (value >= 0xd000 && value < 0xe000) {
        fprintf(stderr, "STOREFORENSIC cpu=%d pc=%08x addr=%08x size=%u value=%08x sp=%08x a15=%08x d0=%08x d15=%08x pcxi=%08x fcx=%08x\n",
          env_cpu(env)->cpu_index, pc, addr, size, value, env->gpr_a[10],env->gpr_a[15],env->gpr_d[0],env->gpr_d[15],env->PCXI,env->FCX);
    }
}

/* Isolated bounded observation. No guest state, deadlines or IRQ semantics change.
 * Only outermost exception intervals are added: nested traps are not double
 * counted. RFE must release the entry CSA frame. Non-LIFO OS context switches,
 * unmatched returns, FCU and windows ending inside a handler invalidate a sample.
 */
#ifdef __linux__
typedef struct TaskExceptionAccount {
    unsigned depth, max_depth, irq, trap, returns, unmatched, overflow, unframed;
    uint32_t frames[32], first_irq_source;
    int64_t cpu, wall, cpu_start, wall_start;
} TaskExceptionAccount;
typedef struct TaskWindowSample {
    int64_t virtual_start, wall, cpu;
    bool valid;
    TaskExceptionAccount exceptions;
} TaskWindowSample;
typedef struct TaskWindowState {
    bool active;
    unsigned count, restarted;
    uint32_t start_pcxi;
    int64_t virtual_start, wall_start, cpu_start;
    TaskExceptionAccount exceptions;
    TaskWindowSample samples[128];
} TaskWindowState;
static TaskWindowState task_windows[8];
static int64_t task_window_after;
static bool task_irq_enabled;
static bool task_caller_trace;

static int64_t task_window_clock(clockid_t clock)
{
    struct timespec ts;
    clock_gettime(clock, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

typedef struct TaskMmioStat {
    uint64_t addr, count, sampled, cpu, wall;
    uint64_t wait_cpu, wait_wall, service_cpu, service_wall, lockless;
    bool write;
} TaskMmioStat;
static bool task_mmio_enabled;
static unsigned task_mmio_period = 16;
static TaskMmioStat task_mmio_stats[8][256];
static struct {
    bool open, marked;
    int64_t middle_cpu, middle_wall;
    unsigned slot;
    int64_t cpu, wall;
    uint64_t incomplete, overflow;
} task_mmio_state[8];

static bool tricore_task_mmio_begin(CPUState *cs, uint64_t addr, bool write)
{
    unsigned c = cs->cpu_index;
    unsigned slot = ((addr >> 2) ^ (addr >> 12) ^ write) & 255;
    if (!task_mmio_enabled || c >= 8 || !task_windows[c].active ||
        task_windows[c].exceptions.depth) {
        return false;
    }
    task_mmio_state[c].incomplete += task_mmio_state[c].open;
    task_mmio_state[c].open = false;
    for (unsigned i = 0; i < 256; i++, slot = (slot + 1) & 255) {
        TaskMmioStat *s = &task_mmio_stats[c][slot];
        if (!s->count || (s->addr == addr && s->write == write)) {
            s->addr = addr;
            s->write = write;
            s->count++;
            if ((s->count - 1) & (task_mmio_period - 1)) {
                return false;
            }
            task_mmio_state[c].slot = slot;
            task_mmio_state[c].open = true;
            task_mmio_state[c].marked = false;
            task_mmio_state[c].wall = task_window_clock(CLOCK_MONOTONIC);
            task_mmio_state[c].cpu = task_window_clock(CLOCK_THREAD_CPUTIME_ID);
            return true;
        }
    }
    task_mmio_state[c].overflow++;
    return false;
}

static void tricore_task_mmio_locked(CPUState *cs, bool lockless)
{
    unsigned c = cs->cpu_index;
    assert(task_mmio_state[c].open && !task_mmio_state[c].marked);
    task_mmio_state[c].middle_wall = task_window_clock(CLOCK_MONOTONIC);
    task_mmio_state[c].middle_cpu = task_window_clock(CLOCK_THREAD_CPUTIME_ID);
    task_mmio_state[c].marked = true;
    task_mmio_stats[c][task_mmio_state[c].slot].lockless += lockless;
}

static void tricore_task_mmio_end(CPUState *cs, uint64_t addr, bool write)
{
    unsigned c = cs->cpu_index;
    int64_t cpu = task_window_clock(CLOCK_THREAD_CPUTIME_ID) - task_mmio_state[c].cpu;
    int64_t wall = task_window_clock(CLOCK_MONOTONIC) - task_mmio_state[c].wall;
    TaskMmioStat *s = &task_mmio_stats[c][task_mmio_state[c].slot];
    task_mmio_state[c].open = false;
    s->sampled++;
    s->cpu += cpu;
    s->wall += wall;
    assert(task_mmio_state[c].marked);
    int64_t wait_cpu = task_mmio_state[c].middle_cpu - task_mmio_state[c].cpu;
    int64_t wait_wall = task_mmio_state[c].middle_wall - task_mmio_state[c].wall;
    assert(wait_cpu >= 0 && wait_cpu <= cpu && wait_wall >= 0 && wait_wall <= wall);
    s->wait_cpu += wait_cpu;
    s->wait_wall += wait_wall;
    s->service_cpu += cpu - wait_cpu;
    s->service_wall += wall - wait_wall;
}

static void task_mmio_dump(void)
{
    if (!task_mmio_enabled) {
        return;
    }
    for (unsigned c = 0; c < 8; c++) {
        if (!task_windows[c].count && !task_windows[c].active) {
            continue;
        }
        fprintf(stderr, "TASKMMIO_SUM cpu=%u incomplete=%"PRIu64
                " overflow=%"PRIu64" open=%u period=%u\n", c,
                task_mmio_state[c].incomplete, task_mmio_state[c].overflow,
                task_mmio_state[c].open, task_mmio_period);
        for (unsigned n = 0; n < 256; n++) {
            TaskMmioStat *s = &task_mmio_stats[c][n];
            if (s->count) {
                fprintf(stderr, "TASKMMIO cpu=%u addr=%"PRIx64" write=%u"
                        " count=%"PRIu64" cpu_ns=%"PRIu64" wall=%"PRIu64
                        " sampled=%"PRIu64" wait_cpu=%"PRIu64" wait_wall=%"PRIu64
                        " service_cpu=%"PRIu64" service_wall=%"PRIu64
                        " lockless=%"PRIu64"\n",
                        c, s->addr, s->write, s->count, s->cpu, s->wall, s->sampled,
                        s->wait_cpu, s->wait_wall, s->service_cpu, s->service_wall,
                        s->lockless);
            }
        }
    }
}

void tricore_task_exception_enter(CPUTriCoreState *env, uint32_t frame,
                                  unsigned exception, unsigned source)
{
    unsigned cpu = env_cpu(env)->cpu_index;
    TaskExceptionAccount *a;
    TimelineExceptionFrame *entry;

    /* No global atomic/cache-line traffic for a disabled observer.  The
     * independent task-window IRQ accounting below still runs when enabled.
     * Timeline configuration is fixed before vCPUs start. */
    if (unlikely(tc4x_timeline_enabled()) &&
        cpu < 8 && timeline_exception_depth[cpu] <
                   TIMELINE_EXCEPTION_DEPTH) {
        entry = &timeline_exception_frames[cpu]
                                      [timeline_exception_depth[cpu]++];
        *entry = (TimelineExceptionFrame) {
            .token = qatomic_fetch_inc(&timeline_exception_token) + 1,
            .frame = frame,
            .source = source,
            .irq = exception == EXCP_IRQ,
        };
        if (entry->irq) {
            tc4x_timeline_record(TC4X_TL_IRQ_CPU_ENTER, source,
                cpu, env->PC, entry->token, frame, exception, env->PSW);
        }
        if (unlikely(tc4x_timeline_mmio_context_enabled)) {
            tc4x_timeline_mmio_note_exception(
                env_cpu(env), true, exception == EXCP_IRQ);
        }
    }
    if (!task_irq_enabled || cpu >= 8 || !task_windows[cpu].active) {
        return;
    }
    a = &task_windows[cpu].exceptions;
    if (exception == EXCP_IRQ) {
        if (!a->irq) {
            a->first_irq_source = source;
        }
        a->irq++;
    } else {
        a->trap++;
    }
    if (!frame) {
        a->unframed++;
        return;
    }
    if (a->depth == ARRAY_SIZE(a->frames)) {
        a->overflow++;
        return;
    }
    if (!a->depth) {
        a->wall_start = task_window_clock(CLOCK_MONOTONIC);
        a->cpu_start = task_window_clock(CLOCK_THREAD_CPUTIME_ID);
    }
    a->frames[a->depth++] = frame;
    a->max_depth = MAX(a->max_depth, a->depth);
}

void tricore_task_exception_return(CPUTriCoreState *env, uint32_t frame)
{
    unsigned cpu = env_cpu(env)->cpu_index;
    TaskExceptionAccount *a;
    TimelineExceptionFrame *entry;

    if (unlikely(tc4x_timeline_enabled()) &&
        cpu < 8 && timeline_exception_depth[cpu]) {
        entry = &timeline_exception_frames[cpu]
                                      [--timeline_exception_depth[cpu]];
        if (entry->irq) {
            tc4x_timeline_record(TC4X_TL_IRQ_EXIT, entry->token,
                cpu, env->PC, frame, entry->source, env->PSW, 0);
        }
        if (unlikely(tc4x_timeline_mmio_context_enabled)) {
            tc4x_timeline_mmio_note_exception(
                env_cpu(env), false, entry->irq);
        }
    }
    if (!task_irq_enabled || cpu >= 8 || !task_windows[cpu].active) {
        return;
    }
    a = &task_windows[cpu].exceptions;
    if (!a->depth || a->frames[a->depth - 1] != frame) {
        a->unmatched++;
        a->depth = 0;
        return;
    }
    a->returns++;
    if (!--a->depth) {
        a->cpu += task_window_clock(CLOCK_THREAD_CPUTIME_ID) - a->cpu_start;
        a->wall += task_window_clock(CLOCK_MONOTONIC) - a->wall_start;
    }
}

static void task_window_dump(void)
{
    task_mmio_dump();
    for (unsigned cpu = 0; cpu < 8; cpu++) {
        TaskWindowState *w = &task_windows[cpu];
        if (!w->count && !w->active) {
            continue;
        }
        fprintf(stderr, "TASKWIN_SUM cpu=%u count=%u restarted=%u open=%u\n",
                cpu, w->count, w->restarted, w->active);
        for (unsigned n = 0; n < w->count; n++) {
            TaskWindowSample *s = &w->samples[n];
            TaskExceptionAccount *a = &s->exceptions;
            fprintf(stderr, "TASKWIN cpu=%u sample=%u virtual_start=%"PRId64
                    " wall=%"PRId64" cpu_ns=%"PRId64"\n",
                    cpu, n, s->virtual_start, s->wall, s->cpu);
            if (task_irq_enabled) {
                fprintf(stderr, "TASKIRQ cpu=%u sample=%u valid=%u irq=%u"
                        " trap=%u returns=%u depth=%u max_depth=%u unmatched=%u"
                        " overflow=%u unframed=%u first_source=%u"
                        " exception_cpu=%"PRId64" exception_wall=%"PRId64"\n",
                        cpu, n, s->valid, a->irq, a->trap, a->returns,
                        a->depth, a->max_depth, a->unmatched, a->overflow,
                        a->unframed, a->first_irq_source, a->cpu, a->wall);
            }
        }
    }
}

static void __attribute__((constructor)) task_window_runtime_init(void)
{
    const char *after = getenv("TC4X_TASK_AFTER_NS");
    const char *call_targets = getenv("TC4X_CALL_TRACE_TARGETS");
    task_window_after = after ? g_ascii_strtoll(after, NULL, 0) : 40000000000LL;
    const char *ret_rw = getenv("TC4X_RET_CONTEXT_RW");

    ret_context_rw = !(ret_rw && !strcmp(ret_rw, "0"));
    task_irq_enabled = getenv("TC4X_TASK_IRQ_ACCOUNT") != NULL;
    task_mmio_enabled = task_irq_enabled && getenv("TC4X_TASK_MMIO") != NULL;
    task_caller_trace = getenv("TC4X_TASK_CALLER_TRACE") != NULL;
    if (call_targets) {
        g_auto(GStrv) parts = g_strsplit(call_targets, ",", -1);
        for (unsigned i = 0; parts[i] && call_trace_target_count <
                 ARRAY_SIZE(call_trace_targets); i++) {
            if (parts[i][0]) {
                call_trace_targets[call_trace_target_count++] =
                    g_ascii_strtoull(parts[i], NULL, 0) & ~1u;
            }
        }
    }
    if (task_mmio_enabled) {
        const char *period = getenv("TC4X_TASK_MMIO_PERIOD");
        if (period) {
            task_mmio_period = g_ascii_strtoull(period, NULL, 0);
            assert(task_mmio_period >= 1 && task_mmio_period <= 1024 &&
                   !(task_mmio_period & (task_mmio_period - 1)));
        }
        tc4x_task_mmio_begin_cb = tricore_task_mmio_begin;
        tc4x_task_mmio_locked_cb = tricore_task_mmio_locked;
        tc4x_task_mmio_end_cb = tricore_task_mmio_end;
    }
    if (getenv("TC4X_TASK_START_PC") && getenv("TC4X_TASK_END_PC")) {
        atexit(task_window_dump);
    }
}

void HELPER(diagnostic_task_window)(CPUTriCoreState *env, uint32_t start)
{
    unsigned index = env_cpu(env)->cpu_index;
    TaskWindowState *w;
    int64_t now;
    /* This host-time observer is deliberately inactive under icount. */
    if (icount_enabled() || index >= 8) {
        return;
    }
    w = &task_windows[index];
    if (w->count == ARRAY_SIZE(w->samples)) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (now < task_window_after) {
        return;
    }
    if (start) {
        w->restarted += w->active;
        memset(&w->exceptions, 0, sizeof(w->exceptions));
        w->active = true;
        w->start_pcxi = env->PCXI;
        w->virtual_start = now;
        w->wall_start = task_window_clock(CLOCK_MONOTONIC);
        w->cpu_start = task_window_clock(CLOCK_THREAD_CPUTIME_ID);
        if (task_caller_trace) {
            fprintf(stderr, "TASKCALL cpu=%u pc=%08x return_pc=%08x"
                    " a10=%08x a15=%08x pcxi=%08x virt_ns=%"PRId64"\n",
                    index, env->PC, env->gpr_a[11], env->gpr_a[10],
                    env->gpr_a[15], env->PCXI, now);
        }
    } else if (w->active) {
        TaskWindowSample *s = &w->samples[w->count++];
        TaskExceptionAccount *a = &w->exceptions;
        s->cpu = task_window_clock(CLOCK_THREAD_CPUTIME_ID) - w->cpu_start;
        s->wall = task_window_clock(CLOCK_MONOTONIC) - w->wall_start;
        s->virtual_start = w->virtual_start;
        s->valid = !a->depth && !a->unmatched && !a->overflow && !a->unframed &&
                   a->returns == a->irq + a->trap &&
                   a->cpu >= 0 && a->cpu <= s->cpu &&
                   a->wall >= 0 && a->wall <= s->wall &&
                   w->start_pcxi == env->PCXI;
        s->exceptions = *a;
        w->active = false;
    }
}

void HELPER(tc4x_timeline_pc)(CPUTriCoreState *env, uint32_t event,
                              uint32_t pc, uint32_t a0, uint32_t a1,
                              uint32_t a2, uint32_t a3)
{
    tc4x_timeline_record_pc_event(
        event, env_cpu(env)->cpu_index, pc, a0, a1, a2, a3);
}

void HELPER(tc4x_timeline_ret)(CPUTriCoreState *env, uint32_t pc)
{
    uint32_t watch[3] = { 0, 0, 0 };

    for (unsigned i = 0; i < ARRAY_SIZE(watch); i++) {
        uint32_t address = tc4x_timeline_watch_addr(i);

        if (address) {
            watch[i] = cpu_ldub_data_ra(env, address, GETPC());
        }
    }
    tc4x_timeline_record_ret(
        env_cpu(env)->cpu_index, pc, env->gpr_d[2],
        watch[0], watch[1], watch[2]);
}

void HELPER(tc4x_timeline_mmio_insn)(CPUTriCoreState *env, uint32_t pc)
{
    tc4x_timeline_mmio_set_pc(env_cpu(env), pc);
}
#else
void HELPER(diagnostic_task_window)(CPUTriCoreState *env, uint32_t start) { }
void HELPER(tc4x_timeline_pc)(CPUTriCoreState *env, uint32_t event,
                              uint32_t pc, uint32_t a0, uint32_t a1,
                              uint32_t a2, uint32_t a3) { }
void HELPER(tc4x_timeline_ret)(CPUTriCoreState *env, uint32_t pc) { }
void HELPER(tc4x_timeline_mmio_insn)(CPUTriCoreState *env, uint32_t pc) { }
void tricore_task_exception_enter(CPUTriCoreState *env, uint32_t frame,
                                  unsigned exception, unsigned source) { }
void tricore_task_exception_return(CPUTriCoreState *env, uint32_t frame) { }
#endif

/* Bounded diagnostic ring. No guest memory read/write, timing correction,
 * interrupt masking or firmware patching is performed by this observer. */
typedef struct MemTrace390Event {
    int64_t ns;
    uint32_t pc, address, value, icr, psw;
    uint16_t cpu, operation;
} MemTrace390Event;

static struct {
    QemuMutex lock;
    uint32_t pc_lo, pc_hi, addr_lo, addr_hi, addr2_lo, addr2_hi, trigger;
    uint64_t count, stop_at;
    bool enabled, frozen, dumped;
    uint8_t pair[2];
    MemTrace390Event ring[8192];
} memtrace390;
static gsize memtrace390_once;

static void memtrace390_dump(void)
{
    if (!memtrace390.count || memtrace390.dumped) {
        return;
    }
    memtrace390.dumped = true;
    fprintf(stderr, "MEMTRACE390 begin count=%" PRIu64 " trigger=%" PRIu64 "\n",
            memtrace390.count, memtrace390.stop_at);
    uint64_t first = memtrace390.count > 8192 ? memtrace390.count - 8192 : 0;
    for (uint64_t seq = first; seq < memtrace390.count; seq++) {
        MemTrace390Event *e = &memtrace390.ring[seq % 8192];
        fprintf(stderr, "MEMTRACE390 seq=%" PRIu64 " ns=%" PRId64
                " cpu=%u op=%u pc=%08x addr=%08x val=%08x icr=%08x psw=%08x\n",
                seq, e->ns, e->cpu, e->operation, e->pc, e->address,
                e->value, e->icr, e->psw);
    }
    fprintf(stderr, "MEMTRACE390 end\n");
}

bool tricore_memtrace_pc(uint32_t pc)
{
    if (g_once_init_enter(&memtrace390_once)) {
        const char *s = getenv("TC4X_MEMTRACE390");
        if (s) {
            unsigned lo, hi, alo, ahi, trigger, a2lo = 0, a2hi = 0;
            int n = sscanf(s, "%x:%x:%x:%x:%x:%x:%x", &lo, &hi, &alo, &ahi, &trigger, &a2lo, &a2hi);
            if ((n != 5 && n != 7) || (n == 7 && a2lo >= a2hi) || lo >= hi || alo >= ahi || trigger < alo || trigger + 1 >= ahi) {
                fprintf(stderr, "Invalid TC4X_MEMTRACE390 configuration\n");
                abort();
            }
            memtrace390.enabled = true;
            memtrace390.pc_lo = lo; memtrace390.pc_hi = hi;
            memtrace390.addr_lo = alo; memtrace390.addr_hi = ahi;
            memtrace390.trigger = trigger;
            memtrace390.addr2_lo = a2lo; memtrace390.addr2_hi = a2hi;
            memtrace390.pair[0] = memtrace390.pair[1] = 0;
            qemu_mutex_init(&memtrace390.lock);
            atexit(memtrace390_dump);
        }
        g_once_init_leave(&memtrace390_once, 1);
    }
    return memtrace390.enabled && pc >= memtrace390.pc_lo && pc < memtrace390.pc_hi;
}

static void memtrace390_record(CPUTriCoreState *env, uint32_t pc,
                              uint32_t address, uint32_t value, uint32_t op)
{
    if (!tricore_memtrace_pc(pc) || (op < 2 &&
        (address < memtrace390.addr_lo || address >= memtrace390.addr_hi) &&
        (address < memtrace390.addr2_lo || address >= memtrace390.addr2_hi))) {
        return;
    }
    qemu_mutex_lock(&memtrace390.lock);
    if (!memtrace390.frozen) {
        MemTrace390Event *e = &memtrace390.ring[memtrace390.count++ % 8192];
        *e = (MemTrace390Event) { .ns = get_clock(), .pc = pc,
            .address = address, .value = value, .icr = env->ICR, .psw = env->PSW,
            .cpu = env_cpu(env)->cpu_index, .operation = op };
        if (op < 2 && address >= memtrace390.trigger && address <= memtrace390.trigger + 1) {
            memtrace390.pair[address - memtrace390.trigger] = value;
            if (!memtrace390.stop_at && op == 1 && memtrace390.pair[0] == 255 &&
                memtrace390.pair[1] == 255) {
                memtrace390.stop_at = memtrace390.count + 128;
            }
        }
        if (memtrace390.stop_at && memtrace390.count >= memtrace390.stop_at) {
            /* Reset writes Header before Tail; don't stop observing on that
             * legitimate intermediate state. Retain only a persistent pair. */
            if (memtrace390.pair[0] == 255 && memtrace390.pair[1] == 255) {
                memtrace390.frozen = true; /* Print only at process exit. */
            } else {
                memtrace390.stop_at = 0;
            }
        }
    }
    qemu_mutex_unlock(&memtrace390.lock);
}

void HELPER(memtrace)(CPUTriCoreState *env, uint32_t pc, uint32_t address,
                      uint32_t value, uint32_t op)
{
    memtrace390_record(env, pc, address, value & 255, op);
}

void tricore_memtrace_irq(CPUTriCoreState *env, uint32_t pc, uint32_t source)
{
    memtrace390_record(env, pc, 0, source, 2);
}
