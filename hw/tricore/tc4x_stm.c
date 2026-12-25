/*
 * TC4x CPU system timer, without virtualization.
 *
 * TC4Z SFR definitions and TC4Dx UM 1.1 sections 4.5 and 4.6.1.168-176.
 * VM1 is the only accessible bank when virtualization is disabled; RELTIM
 * aliases ABS. The TC3 STM has a different layout and remains separate.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "system/cpus.h"
#include "exec/icount.h"
#include "qemu/main-loop.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/tricore/tc4x_stm.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qemu/host-utils.h"
#include "system/tc4x_irq_window_diag.h"
#include "system/tc4x_timeline.h"
#include "cpu.h"

static int64_t stm_lock_trace_threshold_ns;
static __thread int64_t stm_trace_cpu_start_ns;
static __thread int64_t stm_schedule_timer_cpu_ns;
static __thread int64_t stm_schedule_publish_cpu_ns;
static bool stm_write_defer_rearm;
static bool stm_fast_late_diag;

static void stm_fast_late_dump(void);

static void __attribute__((constructor)) stm_lock_trace_init(void)
{
    const char *setting = getenv("TC4X_STM_LOCK_TRACE_US");

    if (setting) {
        stm_lock_trace_threshold_ns =
            MAX(1, g_ascii_strtoll(setting, NULL, 10)) * 1000;
    }
    stm_write_defer_rearm = getenv("TC4X_STM_WRITE_DEFER_REARM") != NULL;
    stm_fast_late_diag = getenv("TC4X_STM_FASTLATE") != NULL;
    if (stm_fast_late_diag) {
        atexit(stm_fast_late_dump);
    }
}

static int64_t stm_trace_cpu_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int64_t stm_host_clock_ns(clockid_t clock_id)
{
    struct timespec ts;

    clock_gettime(clock_id, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* Natural fast-write-path diagnostics. These stay dormant unless explicitly
 * enabled and never disable FASTWRITE, so their timing is representative of
 * the production path. A successful ABS read followed by CMP write records
 * the complete guest interval without per-instruction tracing. */
typedef struct {
    uint64_t seq;
    int64_t virtual_ns;
    int64_t mono_ns;
    int64_t raw_ns;
    int64_t cpu_ns;
    int64_t read_virtual_ns;
    int64_t read_mono_ns;
    int64_t read_raw_ns;
    int64_t read_cpu_ns;
    int64_t schedule_delay_ns;
    int64_t read_to_write_ticks;
    uint32_t counter;
    uint32_t old_cmp;
    uint32_t value;
    uint32_t late_ticks;
    uint32_t read_value;
    uint32_t pc;
    uint32_t read_pc;
    uint32_t isr;
    uint32_t icr;
    int tid;
    uint16_t core;
    uint8_t cmp;
    uint8_t paired;
} StmFastLateRecord;

typedef struct {
    uint64_t abs_reads;
    uint64_t cmp_writes;
    uint64_t paired_reads;
    uint64_t late_writes;
    uint64_t late_100us;
    uint64_t late_500us;
    uint64_t late_1ms;
    uint64_t read_write_1ms;
    uint64_t wrap_waits;
    uint64_t max_late_ticks;
    uint64_t max_read_to_write_ticks;
    uint64_t max_schedule_delay_ns;
} StmFastLateStats;

typedef struct {
    bool valid;
    int tid;
    uint16_t core;
    uint32_t value;
    uint32_t pc;
    int64_t virtual_ns;
    int64_t mono_ns;
    int64_t raw_ns;
    int64_t cpu_ns;
} StmFastAbsRead;

static StmFastLateRecord stm_fast_late_ring[8 * 64];
static StmFastLateStats stm_fast_late_stats[8];
static uint64_t stm_fast_late_seq;
static __thread StmFastAbsRead stm_fast_abs_read;

static void stm_fast_late_dump(void)
{
    for (unsigned i = 0; i < 8; i++) {
        StmFastLateStats *stats = &stm_fast_late_stats[i];

        if (!stats->abs_reads && !stats->cmp_writes) {
            continue;
        }
        fprintf(stderr, "STMFASTCOUNT core=%u abs_reads=%" PRIu64
                " cmp_writes=%" PRIu64 " paired=%" PRIu64
                " late_any=%" PRIu64 " late_100us=%" PRIu64
                " late_500us=%" PRIu64 " late_1ms=%" PRIu64
                " read_write_1ms=%" PRIu64 " wrap_waits=%" PRIu64
                " max_late_ticks=%" PRIu64
                " max_read_to_write_ticks=%" PRIu64
                " max_schedule_delay_ns=%" PRIu64 "\n",
                i, stats->abs_reads, stats->cmp_writes,
                stats->paired_reads, stats->late_writes,
                stats->late_100us, stats->late_500us, stats->late_1ms,
                stats->read_write_1ms, stats->wrap_waits,
                stats->max_late_ticks, stats->max_read_to_write_ticks,
                stats->max_schedule_delay_ns);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(stm_fast_late_ring); i++) {
        StmFastLateRecord *record = &stm_fast_late_ring[i];
        int64_t read_age_virtual_ns;
        int64_t read_age_mono_ns;
        int64_t read_age_raw_ns;
        int64_t read_age_cpu_ns;

        if (!record->seq) {
            continue;
        }
        read_age_virtual_ns = record->virtual_ns - record->read_virtual_ns;
        read_age_mono_ns = record->mono_ns - record->read_mono_ns;
        read_age_raw_ns = record->raw_ns - record->read_raw_ns;
        read_age_cpu_ns = record->cpu_ns - record->read_cpu_ns;
        fprintf(stderr, "STMFASTLATE seq=%" PRIu64 " core=%u cmp=%u"
                " now=%" PRId64 " counter=%08x old=%08x value=%08x"
                " late_ticks=%u pc=%08x paired=%u read_value=%08x"
                " read_pc=%08x read_to_write_ticks=%" PRId64
                " read_age_virtual_ns=%" PRId64
                " read_age_mono_ns=%" PRId64
                " read_age_raw_ns=%" PRId64
                " read_age_cpu_ns=%" PRId64
                " schedule_delay_ns=%" PRId64
                " mono_ns=%" PRId64 " raw_ns=%" PRId64
                " cpu_ns=%" PRId64 " tid=%d isr=%x icr=%x\n",
                record->seq, record->core, record->cmp, record->virtual_ns,
                record->counter, record->old_cmp, record->value,
                record->late_ticks, record->pc, record->paired,
                record->read_value, record->read_pc,
                record->read_to_write_ticks, read_age_virtual_ns,
                read_age_mono_ns, read_age_raw_ns, read_age_cpu_ns,
                record->schedule_delay_ns, record->mono_ns, record->raw_ns,
                record->cpu_ns, record->tid, record->isr, record->icr);
    }
}

static void stm_fast_late_note_read(TC4xStmState *s, uint32_t value,
                                    int64_t now)
{
    unsigned core;

    if (!stm_fast_late_diag || !s->owner_cpu) {
        return;
    }
    core = TRICORE_CPU(s->owner_cpu)->env.CORE_ID & 7;
    stm_fast_late_stats[core].abs_reads++;
    stm_fast_abs_read.valid = true;
    stm_fast_abs_read.tid = qemu_get_thread_id();
    stm_fast_abs_read.core = core;
    stm_fast_abs_read.value = value;
    stm_fast_abs_read.pc = current_cpu ?
        TRICORE_CPU(current_cpu)->env.PC : 0;
    stm_fast_abs_read.virtual_ns = now;
    stm_fast_abs_read.mono_ns = stm_host_clock_ns(CLOCK_MONOTONIC);
    stm_fast_abs_read.raw_ns = stm_host_clock_ns(CLOCK_MONOTONIC_RAW);
    stm_fast_abs_read.cpu_ns = stm_trace_cpu_ns();
}

static void stm_fast_late_note_write(TC4xStmState *s, hwaddr offset,
                                     uint32_t counter, uint32_t old_cmp,
                                     uint32_t value, int64_t now,
                                     int64_t mono_ns, int64_t raw_ns,
                                     int64_t cpu_ns)
{
    StmFastAbsRead read;
    StmFastLateStats *stats;
    unsigned core, cmp, index;
    uint64_t hz, late_ticks = 0, read_to_write_ticks = 0;
    int64_t signed_late, signed_read_to_write;
    int64_t schedule_delay_ns = -1;
    int tid;
    bool paired = false;
    bool report;

    if (!stm_fast_late_diag || !s->owner_cpu ||
        (offset != 0x120 && offset != 0x124)) {
        return;
    }
    core = TRICORE_CPU(s->owner_cpu)->env.CORE_ID & 7;
    cmp = (offset - 0x120) / 4;
    hz = clock_get_hz(s->fstm);
    tid = qemu_get_thread_id();
    read = stm_fast_abs_read;
    stats = &stm_fast_late_stats[core];
    stats->cmp_writes++;

    signed_late = (int32_t)(counter - value);
    if (signed_late > 0) {
        late_ticks = signed_late;
    }
    if (read.valid && read.tid == tid && read.core == core &&
        now >= read.virtual_ns && now - read.virtual_ns <= 1000000000LL) {
        signed_read_to_write = (int32_t)(counter - read.value);
        if (signed_read_to_write > 0) {
            read_to_write_ticks = signed_read_to_write;
        }
        paired = true;
        stats->paired_reads++;
        stm_fast_abs_read.valid = false;
    }
    if (s->due[cmp] >= now) {
        schedule_delay_ns = s->due[cmp] - now;
    }
    if (late_ticks) {
        stats->late_writes++;
        stats->max_late_ticks = MAX(stats->max_late_ticks, late_ticks);
        if (late_ticks >= hz / 10000) {
            stats->late_100us++;
        }
        if (late_ticks >= hz / 2000) {
            stats->late_500us++;
        }
        if (late_ticks >= hz / 1000) {
            stats->late_1ms++;
        }
    }
    if (read_to_write_ticks) {
        stats->max_read_to_write_ticks =
            MAX(stats->max_read_to_write_ticks, read_to_write_ticks);
        if (read_to_write_ticks >= hz / 1000) {
            stats->read_write_1ms++;
        }
    }
    if (schedule_delay_ns > 0) {
        stats->max_schedule_delay_ns =
            MAX(stats->max_schedule_delay_ns, schedule_delay_ns);
        if (schedule_delay_ns >= 1000000000LL) {
            stats->wrap_waits++;
        }
    }
    report = late_ticks >= hz / 1000 ||
             read_to_write_ticks >= hz / 1000 ||
             schedule_delay_ns >= 1000000000LL;
    if (!report) {
        return;
    }

    index = core * 64 +
            (stats->late_1ms + stats->read_write_1ms + stats->wrap_waits) %
            64;
    stm_fast_late_ring[index].seq = ++stm_fast_late_seq;
    stm_fast_late_ring[index].virtual_ns = now;
    stm_fast_late_ring[index].mono_ns = mono_ns;
    stm_fast_late_ring[index].raw_ns = raw_ns;
    stm_fast_late_ring[index].cpu_ns = cpu_ns;
    stm_fast_late_ring[index].read_virtual_ns = read.virtual_ns;
    stm_fast_late_ring[index].read_mono_ns = read.mono_ns;
    stm_fast_late_ring[index].read_raw_ns = read.raw_ns;
    stm_fast_late_ring[index].read_cpu_ns = read.cpu_ns;
    stm_fast_late_ring[index].schedule_delay_ns = schedule_delay_ns;
    stm_fast_late_ring[index].read_to_write_ticks = read_to_write_ticks;
    stm_fast_late_ring[index].counter = counter;
    stm_fast_late_ring[index].old_cmp = old_cmp;
    stm_fast_late_ring[index].value = value;
    stm_fast_late_ring[index].late_ticks = late_ticks;
    stm_fast_late_ring[index].read_value = read.value;
    stm_fast_late_ring[index].pc = current_cpu ?
        TRICORE_CPU(current_cpu)->env.PC : 0;
    stm_fast_late_ring[index].read_pc = read.pc;
    stm_fast_late_ring[index].isr = s->isr;
    stm_fast_late_ring[index].icr = s->icr;
    stm_fast_late_ring[index].tid = tid;
    stm_fast_late_ring[index].core = core;
    stm_fast_late_ring[index].cmp = cmp;
    stm_fast_late_ring[index].paired = paired;
}

static void stm_trace_lock(TC4xStmState *s, const char *site,
                           int64_t start, int64_t acquired, int64_t end)
{
    int64_t duration = end - start;
    int64_t cpu_duration = stm_trace_cpu_ns() - stm_trace_cpu_start_ns;

    if (!stm_lock_trace_threshold_ns || duration < stm_lock_trace_threshold_ns) {
        return;
    }
    fprintf(stderr, "STMLOCK site=%s owner_cpu=%d wait_ns=%" PRId64
            " hold_ns=%" PRId64 " duration_ns=%" PRId64 " virtual_ns=%" PRId64
            " thread_cpu_ns=%" PRId64 " timer_cpu_ns=%" PRId64
            " publish_cpu_ns=%" PRId64
            "\n", site, s->owner_cpu ? s->owner_cpu->cpu_index : -1,
            acquired - start, end - acquired, duration,
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), cpu_duration,
            stm_schedule_timer_cpu_ns, stm_schedule_publish_cpu_ns);
}

static bool stm_suspended(TC4xStmState *s)
{
    unsigned mode = (s->ocs >> 24) & 15;

    return s->debug_enabled && s->suspend_request && (mode == 1 || mode == 2);
}

static bool stm_running(TC4xStmState *s)
{
    return !(s->clc & 2) && clock_is_enabled(s->fstm) && !stm_suspended(s);
}

static void stm_publish_read_snapshot(TC4xStmState *s)
{
    if (!s->fast_read_enabled) {
        return;
    }
    if (!s->snapshot_write_held) {
        seqlock_write_begin(&s->read_sequence);
    }
    qatomic_set(&s->read_snapshot.base, s->base_counter);
    qatomic_set(&s->read_snapshot.fraction, s->fraction);
    qatomic_set(&s->read_snapshot.period, clock_get(s->fstm));
    qatomic_set(&s->read_snapshot.epoch, s->epoch);
    qatomic_set(&s->read_snapshot.due[0], s->due[0]);
    qatomic_set(&s->read_snapshot.due[1], s->due[1]);
    qatomic_set(&s->read_snapshot.cmp[0], s->cmp[0]);
    qatomic_set(&s->read_snapshot.cmp[1], s->cmp[1]);
    qatomic_set(&s->read_snapshot.clc, s->clc);
    qatomic_set(&s->read_snapshot.running, stm_running(s));
    if (!s->snapshot_write_held) {
        seqlock_write_end(&s->read_sequence);
    }
}

static bool stm_read_counter_fast(TC4xStmState *s, hwaddr offset,
                                  uint64_t *value, unsigned size,
                                  MemTxAttrs attrs)
{
    uint64_t base, fraction, period, ticks = 0;
    int64_t epoch, due[2], now;
    uint32_t clc, running, compare = 0;
    bool cmp_read = s->fast_cmp_enabled && size == 4 &&
                    (offset == 0x120 || offset == 0x124);
    bool due_pending;
    unsigned sequence;

    if (!s->fast_read_enabled || attrs.unspecified || attrs.debug ||
        !s->owner_cpu || (size != 4 && size != 8) ||
        (!cmp_read && offset != 0x20 && offset != 0x24 &&
         offset != 0x138 && offset != 0x13c) ||
        (size == 8 && offset != 0x20 && offset != 0x138)) {
        return false;
    }
    sequence = seqlock_read_begin(&s->read_sequence);
    base = qatomic_read(&s->read_snapshot.base);
    fraction = qatomic_read(&s->read_snapshot.fraction);
    period = qatomic_read(&s->read_snapshot.period);
    epoch = qatomic_read(&s->read_snapshot.epoch);
    due[0] = qatomic_read(&s->read_snapshot.due[0]);
    due[1] = qatomic_read(&s->read_snapshot.due[1]);
    clc = qatomic_read(&s->read_snapshot.clc);
    running = qatomic_read(&s->read_snapshot.running);
    if (cmp_read) {
        compare = qatomic_read(&s->read_snapshot.cmp[(offset - 0x120) / 4]);
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    due_pending = (due[0] >= 0 && due[0] <= now) ||
                  (due[1] >= 0 && due[1] <= now);
    if (now < epoch ||
        (due_pending && (!s->fast_read_defer_irq || !s->irq_bh)) ||
        !tricore_cpu_apu_read_fast(&TRICORE_CPU(s->owner_cpu)->env,
                                   offset >= 0x100, attrs) ||
        seqlock_read_retry(&s->read_sequence, sequence)) {
        return false;
    }
    if (due_pending) {
        qemu_bh_schedule(s->irq_bh);
    }
    /* CMP is derived from the same sequenced snapshot as the counter.
     * Pending matches and denied/uncertain permissions still use the locked
     * path above; all writes, reset, clock changes and migration republish. */
    if (cmp_read) {
        *value = (clc & 2) ? 0 : compare;
        return true;
    }
    /* Same fixed-point arithmetic as the authoritative locked counter. */
    if (running) {
        uint64_t elapsed = now - epoch;
        uint64_t lo = elapsed << 32, hi = elapsed >> 32;
        if (!period) {
            return false;
        }
        lo += fraction;
        hi += lo < fraction;
        divu128(&lo, &hi, period);
        ticks = lo;
    }
    *value = (clc & 2) ? 0 : base + ticks;
    if (size == 4) {
        *value = (offset == 0x24 || offset == 0x13c) ?
                 *value >> 32 : (uint32_t)*value;
    }
    if (stm_fast_late_diag && size == 4 &&
        (offset == 0x20 || offset == 0x138)) {
        stm_fast_late_note_read(s, (uint32_t)*value, now);
    }
    return true;
}

static uint64_t stm_counter_state(TC4xStmState *s, int64_t now,
                                  uint64_t *fraction)
{
    uint64_t ticks = 0;

    *fraction = s->fraction;
    if (stm_running(s)) {
        uint64_t elapsed = now - s->epoch;
        uint64_t lo = elapsed << 32, hi = elapsed >> 32;

        lo += s->fraction;
        hi += lo < s->fraction;
        *fraction = divu128(&lo, &hi, clock_get(s->fstm));
        ticks = lo;
    }
    return s->base_counter + ticks;
}

static uint64_t stm_counter(TC4xStmState *s)
{
    uint64_t fraction;

    return stm_counter_state(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                             &fraction);
}

static void stm_commit_counter_at(TC4xStmState *s, int64_t now)
{
    s->base_counter = stm_counter_state(s, now, &s->fraction);
    s->epoch = now;
}

static void stm_commit_counter(TC4xStmState *s)
{
    stm_commit_counter_at(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

/* A vCPU MMIO access can precede the main loop's expired timer callback.
 * Latch the old comparator's match before software changes its configuration
 * or clears ISR. Otherwise rescheduling silently postpones it by a full wrap.
 */
static void stm_latch_matches(TC4xStmState *s, int64_t now)
{
    bool match = false;

    for (unsigned n = 0; n < 2; n++) {
        if (s->due[n] >= 0 && s->due[n] <= now) {
            int64_t due = s->due[n];
            s->due[n] = -1;
            match = true;
            s->isr |= 1 << n;
            tc4x_timeline_record(TC4X_TL_STM_DUE, n,
                s->owner_cpu ? TRICORE_CPU(s->owner_cpu)->env.CORE_ID : -1,
                0, due, now, s->icr, s->isr);
            /* Sticky ISR flags do not gate subsequent match pulses. */
            if (s->icr & (1 << (4 * n))) {
                qemu_irq_pulse(s->irq[(s->icr >> (4 * n + 1)) & 1]);
            }
        }
    }
    /* SMM selects the reset reaction. CMPxEN gates only interrupt requests. */
    if (match && s->reset_enabled) {
        qemu_irq_pulse(s->reset_out);
    }
    if (match) {
        stm_publish_read_snapshot(s);
    }
}

/* Fast MMIO paths cannot pulse a CPU IRQ without the BQL. Record the match
 * under state_lock and let the main loop deliver the pulse from a BH. */
static void stm_latch_matches_deferred(TC4xStmState *s, int64_t now)
{
    bool match = false;
    bool irq_pending = false;

    for (unsigned n = 0; n < 2; n++) {
        if (s->due[n] >= 0 && s->due[n] <= now) {
            int64_t due = s->due[n];
            s->due[n] = -1;
            match = true;
            s->isr |= 1 << n;
            tc4x_timeline_record(TC4X_TL_STM_DUE, n,
                s->owner_cpu ? TRICORE_CPU(s->owner_cpu)->env.CORE_ID : -1,
                0, due, now, s->icr, s->isr);
            if (s->icr & (1 << (4 * n))) {
                unsigned line = (s->icr >> (4 * n + 1)) & 1;

                s->deferred_irq[line] =
                    MIN(s->deferred_irq[line] + 1, UINT8_MAX);
                irq_pending = true;
            }
        }
    }
    if (match) {
        stm_publish_read_snapshot(s);
    }
    if (irq_pending && s->irq_bh) {
        qemu_bh_schedule(s->irq_bh);
    }
}

static void stm_schedule_at(TC4xStmState *s, int64_t now)
{
    int64_t earliest = INT64_MAX;
    int64_t phase_cpu;

    stm_schedule_timer_cpu_ns = 0;
    stm_schedule_publish_cpu_ns = 0;
    stm_commit_counter_at(s, now);
    for (unsigned n = 0; n < 2; n++) {
        uint32_t control = s->cmcon >> (16 * n);
        unsigned start = (control >> 8) & 31;
        unsigned bits = (control & 31) + 1;
        uint64_t period = 1ULL << (start + bits);
        uint64_t target = ((uint64_t)s->cmp[n] << start) & (period - 1);
        uint64_t delta = (target - s->base_counter) & (period - 1);
        uint64_t lo, hi, ns;

        s->due[n] = -1;
        if (!stm_running(s) ||
            (!s->reset_enabled && !(s->icr & (1 << (4 * n))) &&
             (s->isr & (1 << n)))) {
            continue;
        }
        if (!delta) {
            delta = period;
        }
        /* Keep fractional progress across pause/resume and MMIO accesses. */
        mulu64(&lo, &hi, delta, clock_get(s->fstm));
        hi -= lo < s->fraction;
        lo -= s->fraction;
        if (hi >= (1ULL << 31)) {
            continue;
        }
        ns = (hi << 32) | (lo >> 32);
        ns += (uint32_t)lo != 0; /* Round the virtual deadline upward. */
        if (ns >= INT64_MAX - now) {
            continue;
        }
        s->due[n] = now + MAX(ns, 1);
        earliest = MIN(earliest, s->due[n]);
    }
    /*
     * ISCR and same-value writes can leave the hardware deadline unchanged.
     * Keep its existing timer entry: timer_mod would delete/reinsert it and
     * wake the main loop even though there is no new deadline to service.
     * Device callbacks and register accesses are serialized by BQL.
     */
    phase_cpu = stm_lock_trace_threshold_ns ? stm_trace_cpu_ns() : 0;
    if (earliest == INT64_MAX) {
        if (timer_pending(s->timer)) {
            timer_del(s->timer);
        }
    } else if (timer_expire_time_ns(s->timer) != earliest) {
        timer_mod(s->timer, earliest);
    }
    if (stm_lock_trace_threshold_ns) {
        stm_schedule_timer_cpu_ns = stm_trace_cpu_ns() - phase_cpu;
        phase_cpu = stm_trace_cpu_ns();
    }
    stm_publish_read_snapshot(s);
    if (stm_lock_trace_threshold_ns) {
        stm_schedule_publish_cpu_ns = stm_trace_cpu_ns() - phase_cpu;
    }
}

static void stm_schedule(TC4xStmState *s)
{
    stm_schedule_at(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static void stm_tick(void *opaque)
{
    TC4xStmState *s = opaque;
    int64_t start = stm_lock_trace_threshold_ns ?
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    int64_t acquired;
    int64_t now;

    stm_trace_cpu_start_ns = stm_lock_trace_threshold_ns ?
        stm_trace_cpu_ns() : 0;
    qemu_rec_mutex_lock(&s->state_lock);
    acquired = stm_lock_trace_threshold_ns ?
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    tc4x_timeline_record(TC4X_TL_STM_TICK, 0,
        s->owner_cpu ? TRICORE_CPU(s->owner_cpu)->env.CORE_ID : -1,
        0, now, s->base_counter, s->due[0], s->due[1]);
    stm_latch_matches(s, now);
    stm_schedule_at(s, now);
    if (stm_lock_trace_threshold_ns) {
        stm_trace_lock(s, "tick", start, acquired,
                       qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
    }
    qemu_rec_mutex_unlock(&s->state_lock);
}

static void stm_irq_bh(void *opaque)
{
    TC4xStmState *s = opaque;
    int64_t start = stm_lock_trace_threshold_ns ?
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    int64_t acquired;
    int64_t now;

    assert(bql_locked());
    stm_trace_cpu_start_ns = stm_lock_trace_threshold_ns ?
        stm_trace_cpu_ns() : 0;
    qemu_rec_mutex_lock(&s->state_lock);
    acquired = stm_lock_trace_threshold_ns ?
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    for (unsigned line = 0; line < ARRAY_SIZE(s->deferred_irq); line++) {
        while (s->deferred_irq[line]) {
            s->deferred_irq[line]--;
            qemu_irq_pulse(s->irq[line]);
        }
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    stm_latch_matches(s, now);
    if (stm_write_defer_rearm) {
        timer_rearm_suppress_begin();
    }
    stm_schedule_at(s, now);
    if (stm_write_defer_rearm) {
        timer_rearm_suppress_end();
    }
    if (stm_lock_trace_threshold_ns) {
        stm_trace_lock(s, "irq_bh", start, acquired,
                       qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
    }
    qemu_rec_mutex_unlock(&s->state_lock);
}

static uint32_t stm_read_word(TC4xStmState *s, hwaddr offset)
{
    if (offset == 0) {
        return s->clc;
    }
    if (s->clc & 2) {
        return 0;
    }
    switch (offset) {
    case 4: return s->ocs | (stm_suspended(s) ? 1U << 29 : 0);
    case 0x20: case 0x138: return stm_counter(s);
    case 0x24: case 0x13c: return stm_counter(s) >> 32;
    case 0x120: return s->cmp[0];
    case 0x124: return s->cmp[1];
    case 0x128: return s->cmcon;
    case 0x12c: return s->icr;
    case 0x134: return s->isr;
    /* ISCR is write-only. */
    default: return 0;
    }
}

static void stm_apu_error(TC4xStmState *s, hwaddr offset, MemTxAttrs attrs)
{
    CPUTriCoreState *env = &TRICORE_CPU(s->owner_cpu)->env;

    tricore_cpu_apu_violation(env,
        0xf8800000u + env->CORE_ID * 0x40000 + offset, attrs, true);
}

static bool stm_access_valid(TC4xStmState *s, hwaddr offset, unsigned size,
                              MemTxAttrs attrs, bool write)
{
    bool counter = offset == 0x20 || offset == 0x24 ||
                   offset == 0x138 || offset == 0x13c;

    if ((offset & (size - 1)) || (size != 4 && size != 8) ||
        (size == 8 && offset != 0x20 && offset != 0x138) ||
        (write && counter && size != 8) || (write && attrs.user)) {
        return false;
    }
    if (s->owner_cpu && !tricore_cpu_apu_allowed(
            &TRICORE_CPU(s->owner_cpu)->env, offset >= 0x100, attrs, write)) {
        stm_apu_error(s, offset, attrs);
        return false;
    }
    return true;
}

/* Isolated real-time ordering experiment. A CPU observing elapsed STM
 * time must allow already-due device work to become visible first. The
 * main-loop queue and its ordinary deadlines are used without advancing
 * clocks. Nested DMA reads retain normal register behavior, but cannot
 * recursively dispatch the timer list. */
static void stm_sync_elapsed_devices(TC4xStmState *s, hwaddr offset)
{
    static __thread bool dispatching;

    if (!s->global_time_sync_enabled || !current_cpu || dispatching ||
        icount_enabled() ||
        (offset != 0x20 && offset != 0x24 &&
         offset != 0x138 && offset != 0x13c) ||
        !qemu_clock_expired(QEMU_CLOCK_VIRTUAL)) {
        return;
    }
    BQL_LOCK_GUARD();
    dispatching = true;
    qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
    dispatching = false;
}

static MemTxResult stm_read(void *opaque, hwaddr offset, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    TC4xStmState *s = opaque;

    stm_sync_elapsed_devices(s, offset);
    if (stm_read_counter_fast(s, offset, value, size, attrs)) {
        return MEMTX_OK;
    }
    BQL_LOCK_GUARD();
    QEMU_LOCK_GUARD(&s->state_lock);
    *value = 0;
    /* This CPU SFR page is otherwise reserved and used to read zero through
     * the CPU fallback. Map the whole page to avoid subpage redispatch on
     * every counter read; keep the register permission checks below. */
    if (offset >= 0x200) {
        return MEMTX_OK;
    }
    if (!stm_access_valid(s, offset, size, attrs, false)) {
        return MEMTX_ERROR;
    }
    stm_latch_matches(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    if (size == 8 && (offset == 0x20 || offset == 0x138)) {
        *value = (s->clc & 2) ? 0 : stm_counter(s);
    } else {
        *value = stm_read_word(s, offset);
    }
    return MEMTX_OK;
}

static void stm_write_word(TC4xStmState *s, hwaddr offset, uint32_t value,
                            int64_t now)
{
    if (offset == 0x120 || offset == 0x124 || offset == 0x128 ||
        offset == 0x12c) {
        tc4x_timeline_record(TC4X_TL_STM_CMP_WRITE, offset,
            s->owner_cpu ? TRICORE_CPU(s->owner_cpu)->env.CORE_ID : -1,
            0, value, now, s->base_counter,
            offset == 0x120 ? s->cmp[0] :
            offset == 0x124 ? s->cmp[1] : 0);
    }
    if (offset == 0) {
        if ((s->clc & 1) != (value & 1)) {
            stm_commit_counter_at(s, now);
            s->clc = (value & 1) ? 3 : 0;
        }
        return;
    }
    if (s->clc & 2) {
        return;
    }
    switch (offset) {
    case 4:
        if (s->debug_enabled && (value & (1U << 28))) {
            stm_commit_counter_at(s, now);
            s->ocs = value & 0x0f000000;
        }
        break;
    case 0x20: case 0x138:
        stm_commit_counter_at(s, now);
        s->base_counter = (s->base_counter & 0xffffffff00000000ULL) | value;
        break;
    case 0x24: case 0x13c:
        stm_commit_counter_at(s, now);
        s->base_counter = (s->base_counter & UINT32_MAX) |
                          (uint64_t)value << 32;
        break;
    case 0x120:
        s->cmp[0] = value;
        break;
    case 0x124:
        s->cmp[1] = value;
        break;
    case 0x128:
        s->cmcon = value & 0x9f1f9f1f;
        break;
    case 0x12c:
        s->icr = value & 0x33;
        break;
    case 0x130:
        /* Set wins over clear; software sets never generate interrupts. */
        s->isr &= ~((value & 1) | ((value >> 1) & 2));
        s->isr |= ((value >> 1) & 1) | ((value >> 2) & 2);
        break;
    default:
        break;
    }
}


/* Analysis only: bounded observations, emitted after the experiment. */
static struct {
    uint64_t seq, now, counter, hz;
    uint32_t core, cmp, old, value, late, pc, isr, icr;
} stm_diag_ring[8 * 64];
static uint64_t stm_diag_seq, stm_diag_counts[8], stm_diag_writes[8];
static void stm_diag_dump(void)
{
    for (unsigned i = 0; i < 8; i++) {
        fprintf(stderr, "STMLATECOUNT core=%u writes=%" PRIu64 " late=%" PRIu64 "\n",
                i, stm_diag_writes[i], stm_diag_counts[i]);
    }
    for (unsigned n = 0; n < ARRAY_SIZE(stm_diag_ring); n++) {
        if (!stm_diag_ring[n].seq) { continue; }
        fprintf(stderr, "STMLATE seq=%" PRIu64 " core=%u cmp=%u now=%" PRIu64
                " counter=%" PRIx64 " hz=%" PRIu64 " old=%08x value=%08x late=%u pc=%08x isr=%x icr=%x\n",
                stm_diag_ring[n].seq, stm_diag_ring[n].core, stm_diag_ring[n].cmp,
                stm_diag_ring[n].now, stm_diag_ring[n].counter, stm_diag_ring[n].hz,
                stm_diag_ring[n].old, stm_diag_ring[n].value, stm_diag_ring[n].late,
                stm_diag_ring[n].pc, stm_diag_ring[n].isr, stm_diag_ring[n].icr);
    }
}
static void stm_diag_record(TC4xStmState *s, unsigned size, hwaddr offset,
                            uint64_t value, int64_t now)
{
    static int enabled = -1;
    uint64_t fraction, counter;
    unsigned n, core, index;
    uint32_t late;
    if (enabled == -1) {
        enabled = getenv("TC4X_STM_LATE") != NULL;
        if (enabled) { atexit(stm_diag_dump); }
    }
    if (!enabled || size != 4 || !s->owner_cpu ||
        (offset != 0x120 && offset != 0x124)) { return; }
    core = TRICORE_CPU(s->owner_cpu)->env.CORE_ID & 7;
    stm_diag_writes[core]++;
    n = (offset - 0x120) / 4;
    counter = stm_counter_state(s, now, &fraction);
    late = (uint32_t)counter - (uint32_t)value;
    if (((s->cmcon >> (16 * n)) & 0x1f1f) != 31 ||
        !(s->icr & (1 << (4 * n))) || !late || late > 50000000) { return; }
    stm_diag_counts[core]++;
    index = core * 64 + (stm_diag_counts[core] - 1) % 64;
    stm_diag_seq++;
    stm_diag_ring[index].seq = stm_diag_seq;
    stm_diag_ring[index].now = now;
    stm_diag_ring[index].counter = counter;
    stm_diag_ring[index].hz = clock_get_hz(s->fstm);
    stm_diag_ring[index].core = core;
    stm_diag_ring[index].cmp = n;
    stm_diag_ring[index].old = s->cmp[n];
    stm_diag_ring[index].value = value;
    stm_diag_ring[index].late = late;
    stm_diag_ring[index].pc = current_cpu ? TRICORE_CPU(current_cpu)->env.PC : 0;
    stm_diag_ring[index].isr = s->isr;
    stm_diag_ring[index].icr = s->icr;
}

/* Only operations with no immediate IRQ/reset side effect can avoid BQL.
 * State-changing callbacks all take state_lock while already owning BQL.
 * This path owns state_lock only, never acquires BQL, and releases it before
 * falling back. Timer list insertion/removal uses QEMU's timer-list lock. */
static bool stm_write_fast(TC4xStmState *s, hwaddr offset, uint64_t value,
                           unsigned size, MemTxAttrs attrs)
{
    int64_t start = stm_lock_trace_threshold_ns ?
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    int64_t acquired;
    int64_t now;
    bool fastlate_sampled = false;
    uint32_t fastlate_counter = 0;
    uint32_t fastlate_old_cmp = 0;

    if (!s->fast_write_enabled || bql_locked() || attrs.unspecified ||
        attrs.debug || attrs.user || !s->owner_cpu || size != 4 ||
        (offset != 0x120 && offset != 0x124 && offset != 0x130)) {
        return false;
    }
    stm_trace_cpu_start_ns = stm_lock_trace_threshold_ns ?
        stm_trace_cpu_ns() : 0;
    if (unlikely(tc4x_irq_window_is_enabled)) {
        tc4x_irq_window_event(9, offset);
    }
    qemu_rec_mutex_lock(&s->state_lock);
    acquired = stm_lock_trace_threshold_ns ?
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    if (unlikely(tc4x_irq_window_is_enabled)) {
        tc4x_irq_window_event(10, offset);
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (stm_fast_late_diag &&
        (offset == 0x120 || offset == 0x124)) {
        uint64_t fraction;
        unsigned cmp = (offset - 0x120) / 4;

        fastlate_sampled = true;
        fastlate_counter =
            (uint32_t)stm_counter_state(s, now, &fraction);
        fastlate_old_cmp = s->cmp[cmp];
    }
    if (s->clock_changing || s->reset_enabled || (s->clc & 2) ||
        now < s->epoch) {
        if (stm_lock_trace_threshold_ns) {
            stm_trace_lock(s, "write_fast_reject", start, acquired,
                           qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
        }
        qemu_rec_mutex_unlock(&s->state_lock);
        return false;
    }
    bool due_pending = (s->due[0] >= 0 && s->due[0] <= now) ||
                       (s->due[1] >= 0 && s->due[1] <= now);

    if (due_pending && (!s->fast_read_defer_irq || !s->irq_bh)) {
        if (stm_lock_trace_threshold_ns) {
            stm_trace_lock(s, "write_fast_due_reject", start, acquired,
                           qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
        }
        qemu_rec_mutex_unlock(&s->state_lock);
        return false;
    }
    seqlock_write_begin(&s->read_sequence);
    if (!tricore_cpu_apu_write_fast(&TRICORE_CPU(s->owner_cpu)->env,
                                    true, attrs)) {
        seqlock_write_end(&s->read_sequence);
        if (stm_lock_trace_threshold_ns) {
            stm_trace_lock(s, "write_fast_apu_reject", start, acquired,
                           qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
        }
        qemu_rec_mutex_unlock(&s->state_lock);
        return false;
    }
    s->snapshot_write_held = true;
    if (due_pending) {
        stm_latch_matches_deferred(s, now);
    }
    stm_write_word(s, offset, value, now);
    if (unlikely(tc4x_irq_window_is_enabled)) {
        tc4x_irq_window_event(11, offset);
    }
    if (stm_write_defer_rearm) {
        timer_rearm_suppress_begin();
    }
    stm_schedule_at(s, now);
    if (stm_write_defer_rearm) {
        timer_rearm_suppress_end();
    }
    if (fastlate_sampled) {
        stm_fast_late_note_write(
            s, offset, fastlate_counter, fastlate_old_cmp, value, now,
            stm_host_clock_ns(CLOCK_MONOTONIC),
            stm_host_clock_ns(CLOCK_MONOTONIC_RAW),
            stm_trace_cpu_ns());
    }
    if (unlikely(tc4x_irq_window_is_enabled)) {
        tc4x_irq_window_event(12, offset);
    }
    s->snapshot_write_held = false;
    seqlock_write_end(&s->read_sequence);
    if (stm_lock_trace_threshold_ns) {
        stm_trace_lock(s, "write_fast", start, acquired,
                       qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
    }
    qemu_rec_mutex_unlock(&s->state_lock);
    return true;
}

static MemTxResult stm_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    TC4xStmState *s = opaque;
    int prot = offset == 0 ? TRICORE_PROT_SFRE :
               offset == 0x20 ? TRICORE_PROT_SFRSE : -1;
    int64_t now;

    if (stm_write_fast(s, offset, value, size, attrs)) {
        return MEMTX_OK;
    }
    BQL_LOCK_GUARD();
    QEMU_LOCK_GUARD(&s->state_lock);

    /* Reserved CPU SFR bytes used to ignore writes of all widths. */
    if (offset >= 0x200) {
        return MEMTX_OK;
    }
    if (!stm_access_valid(s, offset, size, attrs, true)) {
        return MEMTX_ERROR;
    }
    if (s->owner_cpu && prot >= 0 &&
        !tricore_prot_unlocked(
            TRICORE_CPU(s->owner_cpu)->env.cpu_prot[prot], attrs)) {
        stm_apu_error(s, offset, attrs);
        return MEMTX_ERROR;
    }

    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    stm_diag_record(s, size, offset, value, now);
    if (getenv("TC4X_STM_LATE") && size == 4 &&
        (offset == 0x120 || offset == 0x124) && s->owner_cpu) {
        static unsigned reports[8];
        unsigned n = (offset - 0x120) / 4;
        unsigned core = TRICORE_CPU(s->owner_cpu)->env.CORE_ID;
        uint64_t fraction;
        uint32_t counter = stm_counter_state(s, now, &fraction);
        uint32_t late = counter - (uint32_t)value;
        if (((s->cmcon >> (16 * n)) & 0x1f1f) == 31 &&
            (s->icr & (1 << (4 * n))) && late && late < 50000000 &&
            reports[core & 7]++ < 50) {
            fprintf(stderr, "DIAGNOSTIC late CMP core=%u cmp=%u now=%lld counter=%08x old=%08x new=%08x late_ticks=%u fstm=%llu Hz\n",
                core, n, (long long)now, counter, s->cmp[n], (uint32_t)value,
                late, (unsigned long long)clock_get_hz(s->fstm));
        }
    }
    stm_latch_matches(s, now);
    if (size == 8 && (offset == 0x20 || offset == 0x138)) {
        if (!(s->clc & 2)) {
            s->base_counter = value;
            s->fraction = 0;
            s->epoch = now;
        }
    } else {
        stm_write_word(s, offset, value, now);
        if (size == 8) {
            stm_write_word(s, offset + 4, value >> 32, now);
        }
    }
    stm_schedule_at(s, now);
    return MEMTX_OK;
}

static void stm_clock_changed(void *opaque, ClockEvent event)
{
    TC4xStmState *s = opaque;
    QEMU_LOCK_GUARD(&s->state_lock);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (event == ClockPreUpdate) {
        s->clock_changing = true;
        stm_latch_matches(s, now);
        stm_commit_counter_at(s, now);
        /* Preserve the existing clock-change phase convention. */
        s->fraction = 0;
    } else {
        s->clock_changing = false;
        stm_schedule_at(s, now);
    }
}

static void stm_reset(DeviceState *dev)
{
    TC4xStmState *s = TC4X_STM(dev);
    QEMU_LOCK_GUARD(&s->state_lock);

    memset(s->deferred_irq, 0, sizeof(s->deferred_irq));
    if (!s->debug_retention) {
        stm_commit_counter(s);
        s->ocs = 0;
    }
    /* STM registers and comparator timing belong to the System Reset domain. */
    if (s->application_reset) {
        stm_schedule(s);
        return;
    }
    timer_del(s->timer);
    s->base_counter = 0;
    s->fraction = 0;
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->clc = s->cmcon = s->icr = 0;
    s->cmp[0] = s->cmp[1] = 0;
    /* Both comparators match their reset counter value, with IRQs disabled. */
    s->isr = 3;
    for (unsigned n = 0; n < 2; n++) {
        s->due[n] = -1;
        qemu_irq_lower(s->irq[n]);
    }
    qemu_irq_lower(s->reset_out);
    stm_schedule(s);
}

static bool stm_accepts(void *opaque, hwaddr offset, unsigned size,
                         bool is_write, MemTxAttrs attrs)
{
    /* Preserve the register window's decode error on byte/halfword access. */
    return offset >= 0x200 || size >= 4;
}

static const MemoryRegionOps stm_ops = {
    .read_with_attrs = stm_read, .write_with_attrs = stm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8,
               .accepts = stm_accepts },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void stm_application_reset(void *opaque, int n, int level)
{
    TC4xStmState *s = opaque;
    QEMU_LOCK_GUARD(&s->state_lock);
    s->application_reset = !!level;
}

static void stm_reset_enable(void *opaque, int n, int level)
{
    TC4xStmState *s = opaque;
    QEMU_LOCK_GUARD(&s->state_lock);

    if (s->reset_enabled != !!level) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        stm_latch_matches(s, now);
        s->reset_enabled = !!level;
        stm_schedule_at(s, now);
    }
}

/* Trusted CPU boundary: DE && DBGCFG.EN, and CPUxSUSOUT respectively.
 * No guest MMIO register may assert debug authorization through these pins. */
static void stm_debug_input(void *opaque, int n, int level)
{
    TC4xStmState *s = opaque;
    QEMU_LOCK_GUARD(&s->state_lock);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    stm_latch_matches(s, now);
    stm_commit_counter_at(s, now);
    if (n) {
        s->suspend_request = !!level;
    } else {
        s->debug_enabled = !!level;
    }
    stm_schedule_at(s, now);
}

static void stm_debug_retention(void *opaque, int n, int level)
{
    TC4xStmState *s = opaque;
    QEMU_LOCK_GUARD(&s->state_lock);
    s->debug_retention = !!level;
}

static void stm_init(Object *obj)
{
    TC4xStmState *s = TC4X_STM(obj);

    qemu_rec_mutex_init(&s->state_lock);
    s->due[0] = s->due[1] = -1;
    qdev_init_gpio_in_named(DEVICE(s), stm_debug_input, "debug", 2);
    qdev_init_gpio_in_named(DEVICE(s), stm_debug_retention, "debug-retention", 1);
    qdev_init_gpio_in_named(DEVICE(s), stm_application_reset,
                           "application-reset", 1);
    qdev_init_gpio_in_named(DEVICE(s), stm_reset_enable, "reset-enable", 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->reset_out, "reset", 1);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, stm_tick, s);
    s->irq_bh = qemu_bh_new(stm_irq_bh, s);
    s->fstm = qdev_init_clock_in(DEVICE(s), "fstm", stm_clock_changed, s,
                                ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &stm_ops, s, TYPE_TC4X_STM, 0x4000);
    s->fast_read_enabled = getenv("TC4X_STM_FASTREAD") != NULL;
    s->fast_read_defer_irq =
        getenv("TC4X_STM_FASTREAD_DEFER_IRQ") != NULL;
    s->fast_cmp_enabled = getenv("TC4X_STM_FASTCMP") != NULL &&
                          !icount_enabled();
    s->global_time_sync_enabled = getenv("TC4X_STM_GLOBAL_SYNC") != NULL;
    s->fast_write_enabled = s->fast_read_enabled && !icount_enabled() &&
        !s->global_time_sync_enabled && !getenv("TC4X_STM_LATE") &&
        getenv("TC4X_STM_FASTWRITE") != NULL;
    if (s->global_time_sync_enabled) {
        /* Timed DMA may itself read STM. STM state is sampled only after
         * dispatch, and all state-changing accesses still take the BQL. */
        s->mmio.disable_reentrancy_guard = true;
    }

    if (s->fast_read_enabled) {
        memory_region_enable_lockless_io(&s->mmio);
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned n = 0; n < 2; n++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[n]);
    }
}

static void stm_finalize(Object *obj)
{
    qemu_bh_delete(TC4X_STM(obj)->irq_bh);
    timer_free(TC4X_STM(obj)->timer);
    qemu_rec_mutex_destroy(&TC4X_STM(obj)->state_lock);
}

static int stm_post_load(void *opaque, int version_id)
{
    TC4xStmState *s = opaque;
    QEMU_LOCK_GUARD(&s->state_lock);

    memset(s->deferred_irq, 0, sizeof(s->deferred_irq));
    if ((s->ocs & ~0x0f000000U) ||
        (clock_get(s->fstm) && s->fraction >= clock_get(s->fstm)) ||
        (s->clc != 0 && s->clc != 3) || (s->cmcon & ~0x9f1f9f1fU) ||
        (s->icr & ~0x33U) || (s->isr & ~3U) || s->epoch < 0 ||
        s->epoch > qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) {
        return -EINVAL;
    }
    stm_publish_read_snapshot(s);
    return 0;
}

static int stm_pre_load(void *opaque)
{
    TC4xStmState *s = opaque;
    QEMU_LOCK_GUARD(&s->state_lock);
    TC4X_STM(opaque)->application_reset = false;
    TC4X_STM(opaque)->reset_enabled = false;
    TC4X_STM(opaque)->ocs = 0;
    TC4X_STM(opaque)->fraction = 0;
    TC4X_STM(opaque)->debug_enabled = false;
    TC4X_STM(opaque)->suspend_request = false;
    TC4X_STM(opaque)->debug_retention = false;
    return 0;
}

static bool stm_application_reset_needed(void *opaque)
{
    return TC4X_STM(opaque)->application_reset;
}

static const VMStateDescription vmstate_stm_application_reset = {
    .name = "tc4x-stm/application-reset", .version_id = 1,
    .minimum_version_id = 1, .needed = stm_application_reset_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(application_reset, TC4xStmState),
        VMSTATE_END_OF_LIST()
    },
};

static bool stm_reset_routing_needed(void *opaque)
{
    return TC4X_STM(opaque)->reset_enabled;
}

static const VMStateDescription vmstate_stm_reset_routing = {
    .name = "tc4x-stm/reset-routing", .version_id = 1,
    .minimum_version_id = 1, .needed = stm_reset_routing_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(reset_enabled, TC4xStmState),
        VMSTATE_END_OF_LIST()
    },
};

static bool stm_debug_needed(void *opaque)
{
    TC4xStmState *s = opaque;

    return s->ocs || s->fraction || s->debug_enabled ||
           s->suspend_request || s->debug_retention;
}

static const VMStateDescription vmstate_stm_debug = {
    .name = "tc4x-stm/debug", .version_id = 1, .minimum_version_id = 1,
    .needed = stm_debug_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ocs, TC4xStmState),
        VMSTATE_UINT64(fraction, TC4xStmState),
        VMSTATE_BOOL(debug_enabled, TC4xStmState),
        VMSTATE_BOOL(suspend_request, TC4xStmState),
        VMSTATE_BOOL(debug_retention, TC4xStmState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_stm = {
    .name = TYPE_TC4X_STM, .version_id = 1, .minimum_version_id = 1,
    .pre_load = stm_pre_load, .post_load = stm_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fstm, TC4xStmState),
        VMSTATE_TIMER_PTR(timer, TC4xStmState),
        VMSTATE_UINT32(clc, TC4xStmState),
        VMSTATE_UINT32_ARRAY(cmp, TC4xStmState, 2),
        VMSTATE_UINT32(cmcon, TC4xStmState),
        VMSTATE_UINT32(icr, TC4xStmState),
        VMSTATE_UINT32(isr, TC4xStmState),
        VMSTATE_UINT64(base_counter, TC4xStmState),
        VMSTATE_INT64(epoch, TC4xStmState),
        VMSTATE_INT64_ARRAY(due, TC4xStmState, 2),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_stm_application_reset, &vmstate_stm_reset_routing,
        &vmstate_stm_debug, NULL
    },
};

static void stm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_stm;
    device_class_set_legacy_reset(dc, stm_reset);
}

static const TypeInfo stm_info = {
    .name = TYPE_TC4X_STM, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xStmState), .instance_init = stm_init,
    .instance_finalize = stm_finalize, .class_init = stm_class_init,
};

static void stm_register_types(void)
{
    type_register_static(&stm_info);
}
type_init(stm_register_types)
