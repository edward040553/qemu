/*
 * TC4Z Queued SPI: native registers, short/long/XXL master frames and FIFOs.
 * Source: TC4Zx IfxQspi SFR/iLLD, MCAL Spi driver and Infineon QSPI overview.
 * Slave mode, parity, full SoC trigger routing and electrical timing
 * are not implemented.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_qspi.h"
#include "hw/tricore/tc4x_peripheral_time.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "cpu.h"
#include "system/cpus.h"
#include "exec/icount.h"
#include "qemu/main-loop.h"

#define REG(s, off) ((s)->regs[(off) / 4])
#define GLOBAL(s) REG(s, 0x110)
#define CONFIG(s) REG(s, 0x114)
#define BACON(s) REG(s, 0x118)
#define FLAGS(s) REG(s, 0x140)
#define QSPI_ID 0x00c0c006U
#define OP_RESET 1
#define OP_WORD 2
#define OP_EXPECT 3
#define OP_SOFT_RESET 4

static void qspi_kick(TC4xQspiState *s);
static void qspi_sync(TC4xQspiState *s, bool callback);
static void qspi_publish_status(TC4xQspiState *s);
static MemTxResult qspi_read_locked(void *opaque, hwaddr offset,
                                    uint64_t *result, unsigned size,
                                    MemTxAttrs attrs);
static MemTxResult qspi_write_locked(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size,
                                     MemTxAttrs attrs);
static bool qspi_access_allowed(TC4xQspiState *s, hwaddr off,
                                MemTxAttrs attrs, bool write);
static unsigned qspi_time_divisor = 1;
static int64_t qspi_short_coalesce_ns;
static bool qspi_coalescing;
static bool qspi_sync_device_only;
static bool qspi_local_io_enabled;
static bool qspi_short_any_cpu;
static bool qspi_short_bh_enabled;
static bool qspi_phase_stats_enabled;
static uint64_t qspi_phase_ns[4][6], qspi_phase_calls[4];

static int64_t qspi_thread_cpu_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void qspi_phase_stats_dump(void)
{
    for (unsigned c = 0; c < ARRAY_SIZE(qspi_phase_ns); c++) {
        for (unsigned i = 0; i < ARRAY_SIZE(qspi_phase_ns[c]); i++) {
            fprintf(stderr, "QSPIPHASE class=%u phase=%u calls=%" PRIu64
                    " cpu_ns=%" PRIu64 "\n",
                    c, i, qspi_phase_calls[c], qspi_phase_ns[c][i]);
        }
    }
}

static void qspi_phase_mark(int64_t *last, unsigned class, unsigned phase)
{
    int64_t now;

    if (!qspi_phase_stats_enabled) {
        return;
    }
    now = qspi_thread_cpu_ns();
    qspi_phase_ns[class][phase] += now - *last;
    *last = now;
}

static void __attribute__((constructor)) qspi_timing_init(void)
{
    const char *setting = getenv("TC4X_QSPI_TIME_DIV");
    const char *short_ns = getenv("TC4X_QSPI_SHORT_NS");

    qspi_sync_device_only = getenv("TC4X_QSPI_SYNC_DEVICE") != NULL;
    qspi_local_io_enabled = getenv("TC4X_QSPI_LOCAL_IO") != NULL;
    qspi_short_any_cpu = getenv("TC4X_QSPI_SHORT_ANY_CPU") != NULL;
    qspi_short_bh_enabled = getenv("TC4X_QSPI_SHORT_BH") != NULL;
    qspi_phase_stats_enabled = getenv("TC4X_QSPI_PHASE_STATS") != NULL;
    qspi_short_coalesce_ns = 1000;
    if (qspi_phase_stats_enabled) {
        atexit(qspi_phase_stats_dump);
    }
    if (setting) {
        qspi_time_divisor =
            MIN(16, MAX(1, g_ascii_strtoull(setting, NULL, 0)));
    }
    if (short_ns) {
        qspi_short_coalesce_ns =
            MIN(1000000, MAX(0, g_ascii_strtoll(short_ns, NULL, 0)));
    }
}

static int64_t qspi_phase_now(TC4xQspiState *s)
{
    return s->syncing ? s->sync_time : tc4x_peripheral_time_ns();
}
void tc4x_dma_diag_spi(const char *, uint32_t, uint32_t, uint32_t,
                       uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                       int64_t, int64_t, uint64_t, unsigned);
static void qspi_diag(TC4xQspiState *s, const char *kind, uint32_t off, uint32_t v)
{
    if (s->bus_name && strstr(s->bus_name, "7")) {
        tc4x_dma_diag_spi(kind, off, v, GLOBAL(s), CONFIG(s),
                         FLAGS(s) | (s->tx_count << 16) | (s->rx_count << 20),
                         BACON(s), s->word, s->operation | (s->busy << 8),
                         s->deadline, s->sync_time, clock_get_hz(s->fqspi), s->syncing);
    }
}


static bool qspi_requests_enabled(TC4xQspiState *s)
{
    /* UM 30.3.4: mask all service requests as soon as PAUSE/disable is
     * requested, including while the current frame is still draining.
     * Event flags and requests already latched in the IR remain intact. */
    return !(REG(s, 0) & 3) && (GLOBAL(s) & (1U << 24));
}

static void qspi_mc_event(TC4xQspiState *s, uint32_t flags)
{
    REG(s, 0x1b8) |= flags;
    /* IBL/IAL use USR's physical line, with independent flag/enable bits. */
    if (qspi_requests_enabled(s) &&
        ((flags >> 1) & REG(s, 0x1b8) & 0x00110000)) {
        qemu_irq_pulse(s->irq[4]);
    }
}

static void qspi_event(TC4xQspiState *s, uint32_t flags)
{
    static const uint32_t masks[] = { 0x200, 0x400, 0x1ff, 0x1800, 0x8000 };

    FLAGS(s) |= flags;
    qspi_publish_status(s);
    if (!qspi_requests_enabled(s)) {
        return;
    }
    /* UM 30.3.6.2 / Fig. 695: the request comes from the event, independently
     * of its sticky flag. Re-enabling an old flag must not synthesize a new
     * request; for RX this would cause DMA to read an already empty FIFO. */
    for (unsigned i = 0; i < ARRAY_SIZE(masks); i++) {
        if (flags & CONFIG(s) & masks[i]) {
            qemu_irq_pulse(s->irq[i]);
        }
    }
}

static void qspi_select(TC4xQspiState *s)
{
    uint32_t ssoc = REG(s, 0x148);
    for (unsigned i = 0; i < 16; i++) {
        bool active = s->frame_active && s->active_cs == i &&
                      (ssoc & (1U << (i + 16)));
        bool level = active ? (ssoc >> i) & 1 : !((ssoc >> i) & 1);
        qemu_set_irq(s->cs[i], level);
    }
    qspi_publish_status(s);
}

static uint32_t qspi_status_value(TC4xQspiState *s)
{
    unsigned phase = s->busy ? 4 : s->frame_active ? 6 : 0;

    return FLAGS(s) | (s->tx_count << 16) | (s->rx_count << 20) |
           (s->active_cs << 24) | (phase << 28);
}

static void qspi_publish_status(TC4xQspiState *s)
{
    qatomic_set(&s->status_snapshot, qspi_status_value(s));
}

static void qspi_phase_event(TC4xQspiState *s, unsigned event)
{
    if (((CONFIG(s) >> 22) & 7) == event) {
        qspi_event(s, 0x800);
        if (BACON(s) & (1U << 20)) {
            qspi_event(s, 0x8000);
        }
    }
    if (((CONFIG(s) >> 25) & 7) == event) {
        qspi_event(s, 0x1000);
    }
}

static void qspi_tx_event(TC4xQspiState *s, unsigned before, bool write)
{
    unsigned mode = (CONFIG(s) >> 28) & 3;
    unsigned threshold = ((CONFIG(s) >> 16) & 7) + 1;
    bool event;
    if (mode == 1) {
        event = write ? s->tx_count < 8 : before == 8;
    } else if (mode == 0) {
        event = !write && s->tx_count <= threshold;
    } else {
        event = write ? mode == 3 && s->tx_count < threshold :
                before >= threshold && s->tx_count < threshold;
    }
    if (event) {
        qspi_event(s, 0x200);
    }
    qspi_publish_status(s);
}

static void qspi_rx_event(TC4xQspiState *s, unsigned before, bool read)
{
    unsigned mode = CONFIG(s) >> 30;
    unsigned threshold = (CONFIG(s) >> 19) & 7;
    bool event;
    if (mode == 1) {
        event = read ? s->rx_count != 0 : before == 0;
    } else if (mode == 0) {
        event = !read && s->rx_count >= threshold;
    } else {
        event = read ? mode == 3 && s->rx_count > threshold :
                before <= threshold && s->rx_count > threshold;
    }
    if (event) {
        qspi_event(s, 0x400);
    }
    qspi_publish_status(s);
}

static void qspi_fifo_reset(TC4xQspiState *s)
{
    timer_del(s->timer);
    s->operation = 0;
    s->clock_operation = 0;
    s->soft_reset = 0;
    s->busy = s->frame_active = false;
    s->tx_head = s->tx_count = s->rx_head = s->rx_count = 0;
    s->word = s->word_bacon = 0;
    s->long_remaining = s->word_bits = 0;
    s->block_active = false;
    s->mix_bacon = 0;
    s->mix_remaining = 0;
    s->mix_valid = false;
    s->word_move_counter = false;
    s->trigger_pending = false;
    REG(s, 0x1b4) &= 0xffff;
    FLAGS(s) = 0;
    qspi_select(s);
    qspi_publish_status(s);
}

static void qspi_regs_reset(TC4xQspiState *s)
{
    memset(&REG(s, 0x100), 0, 0x100);
    GLOBAL(s) = 0x000f30ff;
    CONFIG(s) = 0x001b0000;
    BACON(s) = 0x0f871c71;
    REG(s, 0x1bc) = 0x4321;
    for (unsigned i = 0; i < 8; i++) {
        REG(s, 0x120 + i * 4) = 0x1450;
    }
    qspi_select(s);
}

static void qspi_kernel_reset(TC4xQspiState *s)
{
    qspi_fifo_reset(s);
    qspi_regs_reset(s);
}

static MemTxResult qspi_read(void *opaque, hwaddr offset, uint64_t *result,
                             unsigned size, MemTxAttrs attrs)
{
    TC4xQspiState *s = opaque;
    hwaddr off = offset & ~3ULL;
    bool have_bql = bql_locked();
    MemTxResult ret;

    if (s->local_io && !have_bql && off == 0x140 &&
        qspi_access_allowed(s, off, attrs, false) &&
        !tc4x_peripheral_sync_pending(
            current_cpu && current_cpu->cpu_index < 8 ?
            current_cpu->cpu_index : 8)) {
        uint32_t value = qatomic_read(&s->status_snapshot);

        *result = value >> ((offset & 3) * 8);
        return MEMTX_OK;
    }
    if (!have_bql) {
        bql_lock();
    }
    ret = qspi_read_locked(opaque, offset, result, size, attrs);
    if (!have_bql) {
        bql_unlock();
    }
    return ret;
}

static MemTxResult qspi_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size, MemTxAttrs attrs)
{
    TC4xQspiState *s = opaque;
    bool have_bql = bql_locked();
    MemTxResult ret;

    if (!have_bql) {
        bql_lock();
    }
    ret = qspi_write_locked(opaque, offset, value, size, attrs);
    if (!have_bql) {
        bql_unlock();
    }
    if (qspi_short_bh_enabled && s->short_bh) {
        qemu_bh_schedule(s->short_bh);
    }
    return ret;
}

static Clock *qspi_shift_clock(TC4xQspiState *s)
{
    return s->fqspi;
}

static void qspi_timer_stop(TC4xQspiState *s)
{
    int64_t now = qspi_phase_now(s);

    if (s->clock_operation && s->operation == s->clock_operation &&
        timer_pending(s->timer)) {
        if (now >= timer_expire_time_ns(s->timer)) {
            s->clock_remaining = 0;
            s->clock_fraction = 0;
        } else {
            uint64_t elapsed = MAX(now - s->clock_epoch, 0);
            uint64_t lo = elapsed << 32, hi = elapsed >> 32;

            lo += s->clock_fraction;
            hi += lo < s->clock_fraction;
            if (hi >= s->clock_period) {
                s->clock_remaining = 0;
                s->clock_fraction = 0;
            } else {
                s->clock_fraction = divu128(&lo, &hi, s->clock_period);
                if (lo >= s->clock_remaining) {
                    s->clock_remaining = s->clock_fraction = 0;
                } else {
                    s->clock_remaining -= lo;
                }
            }
        }
        s->clock_epoch = now;
    }
    timer_del(s->timer);
    tc4x_peripheral_sync_set_deadline(s, -1);
}

static void qspi_arm(TC4xQspiState *s, unsigned operation,
                     Clock *clock, uint64_t ticks)
{
    uint64_t ns;
    int64_t now = qspi_phase_now(s);

    if (operation == OP_WORD || operation == OP_EXPECT) {
        uint64_t lo, hi;
        uint64_t period = clock_get(clock);

        if (s->clock_operation != operation) {
            s->clock_remaining = ticks;
            s->clock_fraction = 0;
        } else if (s->clock_period != period) {
            /* Preserve the fraction of a cycle across a divider change. */
            mulu64(&lo, &hi, s->clock_fraction, period);
            divu128(&lo, &hi, s->clock_period);
            s->clock_fraction = lo;
        }
        s->clock_operation = operation;
        s->clock_period = period;
        s->clock_epoch = now;
        mulu64(&lo, &hi, s->clock_remaining, s->clock_period);
        hi -= lo < s->clock_fraction;
        lo -= s->clock_fraction;
        /* Remaining time is in 2^-32 ns units. Round the deadline up. */
        ns = (hi << 32) + (lo >> 32) + !!(lo & UINT32_MAX);
    } else {
        s->clock_operation = 0;
        ns = clock_ticks_to_ns(clock, ticks);
    }
    s->operation = operation;
    s->deadline = now + MIN((uint64_t)(INT64_MAX - now), MAX(1, ns));
    timer_mod(s->timer, s->deadline);
    tc4x_peripheral_sync_set_deadline(s, s->deadline);
    qspi_diag(s, "spi-arm", operation, ticks);
}

static uint64_t qspi_word_ticks(TC4xQspiState *s)
{
    uint32_t bacon = s->word_bacon;
    uint32_t econ = REG(s, 0x120 + ((bacon >> 28) & 7) * 4);
    unsigned bits = s->word_bits;
    unsigned bit_ticks = ((econ & 63) + 1) *
                         (1 + ((econ >> 6) & 3) +
                          ((econ >> 8) & 3) + ((econ >> 10) & 3));
    uint64_t ticks = bits * bit_ticks;
    /* Delay fields are in time quanta, prescaled by powers of four. */
    ticks += (1 + ((bacon >> 10) & 7)) << (2 * ((bacon >> 7) & 7));
    if (bacon & 1) {
        ticks += (1 + ((bacon >> 16) & 7)) << (2 * ((bacon >> 13) & 7));
        ticks += (1 + ((bacon >> 4) & 7)) << (2 * ((bacon >> 1) & 7));
    }
    ticks *= (GLOBAL(s) & 255) + 1;
    return DIV_ROUND_UP(ticks, qspi_time_divisor);
}

static unsigned qspi_block_bytes(TC4xQspiState *s)
{
    unsigned length = (BACON(s) >> 23) & 31;

    return length ? length + 1 : MAX(2, (REG(s, 0x154) & 0xffff) + 1);
}

static void qspi_kick(TC4xQspiState *s)
{
    Clock *clock = qspi_shift_clock(s);
    bool reset = s->reset_group_pending || (REG(s, 0xc) & REG(s, 0x10) & 1);

    /* UM 30.3.4.3: a disable request waits for the current frame, not
     * merely its current word. An incomplete long/continuous frame stays
     * in EXPECT. Acknowledged disable leaves the kernel in PAUSE on restart.
     * As elsewhere in this functional model, TRAIL/IDLE finish together. */
    if ((REG(s, 0) & 1) && !s->busy && !s->frame_active) {
        REG(s, 0) |= 2;
        GLOBAL(s) &= ~(1U << 24);
        s->trigger_pending = false;
    }
    if ((REG(s, 0) & 2) || !clock_get(s->fspb)) {
        qspi_timer_stop(s);
        s->operation = 0;
        return;
    }
    if (reset) {
        if (s->operation != OP_RESET) {
            qspi_arm(s, OP_RESET, s->fspb, 4);
        }
        return;
    }
    if (s->soft_reset) {
        if ((GLOBAL(s) & (1U << 29)) && clock_get(clock)) {
            if (s->operation != OP_SOFT_RESET) {
                Clock *slow = clock_get(clock) > clock_get(s->fspb) ?
                              clock : s->fspb;
                qspi_arm(s, OP_SOFT_RESET, slow, 10);
            }
        } else {
            qspi_timer_stop(s);
            s->operation = 0;
        }
        return;
    }
    /* Software PAUSE also takes effect at a frame boundary (UM 30.3.4).
     * Clearing EN must not freeze a word or strand an already queued block. */
    if ((!(GLOBAL(s) & (1U << 24)) && !s->frame_active) ||
        !(GLOBAL(s) & (1U << 29)) ||
        !clock_get(clock)) {
        qspi_timer_stop(s);
        s->operation = 0;
        return;
    }
    if (s->busy) {
        if (!timer_pending(s->timer)) {
            qspi_arm(s, OP_WORD, clock, qspi_word_ticks(s));
        }
        return;
    }
    if ((GLOBAL(s) & (1U << 28)) && !s->frame_active && !s->trigger_pending) {
        return;
    }
    if (s->operation == OP_EXPECT && !s->tx_count) {
        return;
    }
    qspi_timer_stop(s);
    s->operation = 0;
    while (s->tx_count) {
        unsigned before = s->tx_count;
        bool config = s->tx_config[s->tx_head];

        if (!config) {
            if (!(BACON(s) & (1U << 22)) || s->long_remaining) {
                break;
            }
            if (!(BACON(s) & 1)) {
                /* Continuous long data starts another block with the same BACON. */
                s->long_remaining = qspi_block_bytes(s);
                break;
            }
            /* After a long frame, padding data is discarded until new BACON. */
        } else if (s->block_active) {
            qspi_event(s, 2); /* Unexpected configuration inside a data block. */
        } else {
            BACON(s) = s->tx[s->tx_head];
            s->long_remaining = (BACON(s) & (1U << 22)) ?
                                qspi_block_bytes(s) : 0;
        }
        s->tx_head = (s->tx_head + 1) & 7;
        s->tx_count--;
        qspi_tx_event(s, before, false);
    }
    if (s->tx_count) {
        uint32_t econ = REG(s, 0x120 + ((BACON(s) >> 28) & 7) * 4);
        if ((GLOBAL(s) & 0x06800200) ||
            ((CONFIG(s) & 0x2000) && (!(GLOBAL(s) & (1U << 28)) ||
                                     (BACON(s) & (1U << 22)) ||
                                     !(BACON(s) & 1))) ||
            (econ & 0x4000)) {
            qemu_log_mask(LOG_UNIMP, "tc4x-qspi: unsupported frame mode\n");
            qspi_event(s, 2);
            s->trigger_pending = false;
            return;
        }
        if ((REG(s, 0x1b8) & (1U << 31)) && !(BACON(s) & (1U << 22)) &&
            !REG(s, 0x1b4)) {
            /* MCOUNT=0 is outside the documented 1..65535 range. */
            qemu_log_mask(LOG_GUEST_ERROR, "tc4x-qspi: zero move count\n");
            qspi_event(s, 2);
            s->trigger_pending = false;
            return;
        }
        if (s->rx_count == 8 && (GLOBAL(s) & (1U << 21))) {
            return;
        }
        if (!s->frame_active) {
            qspi_phase_event(s, 0);
            qspi_phase_event(s, 1);
            qspi_phase_event(s, 2);
            s->frame_active = true;
            s->active_cs = BACON(s) >> 28;
            qspi_select(s);
        } else if (!s->block_active) {
            qspi_phase_event(s, 7);
        }
        s->word = s->tx[s->tx_head];
        s->trigger_pending = false;
        s->word_bacon = BACON(s);
        s->word_move_counter = (REG(s, 0x1b8) & (1U << 31)) &&
                               !(BACON(s) & (1U << 22));
        if (s->word_move_counter) {
            uint32_t count = REG(s, 0x1b4) >> 16;

            if (!count) {
                count = REG(s, 0x1b4) & 0xffff;
                REG(s, 0x1b4) |= count << 16;
            }
            if (count == 1) {
                s->word_bacon |= 1;
                if (REG(s, 0x1b8) & (1U << 30)) {
                    s->word_bacon = (s->word_bacon & ~0x7e000U) |
                                   ((REG(s, 0x1b8) & 63) << 13);
                }
            }
        }
        if (BACON(s) & (1U << 22)) {
            unsigned bytes = MIN(s->long_remaining, 4);

            /* In MSB-first blocks the partial high word is transmitted first. */
            if ((BACON(s) & (1U << 21)) && (s->long_remaining & 3)) {
                bytes = s->long_remaining & 3;
            }
            s->word_bits = bytes * 8;
            if (s->long_remaining > bytes) {
                s->word_bacon &= ~1U;
            }
        } else {
            s->word_bits = MAX(2, ((BACON(s) >> 23) & 31) + 1);
        }
        if (!(CONFIG(s) & (1U << 13))) {
            s->tx_head = (s->tx_head + 1) & 7;
            s->tx_count--;
            qspi_tx_event(s, s->tx_count + 1, false);
        }
        if (!s->block_active) {
            qspi_phase_event(s, 3);
        }
        s->block_active = (BACON(s) & (1U << 22)) != 0;
        s->busy = true;
        qspi_arm(s, OP_WORD, clock, qspi_word_ticks(s));
    } else if (s->frame_active) {
        qspi_phase_event(s, 6);
        qspi_arm(s, OP_EXPECT, clock,
                  (64ULL << ((GLOBAL(s) >> 10) & 15)) *
                  ((GLOBAL(s) & 255) + 1));
    }
}

static uint32_t qspi_permute(TC4xQspiState *s, uint32_t value)
{
    unsigned mode = REG(s, 0x120 + ((s->word_bacon >> 28) & 7) * 4) >> 30;

    if (mode == 1) {
        return ((value >> 8) & 0x00ff00ff) | ((value << 8) & 0xff00ff00);
    }
    return mode == 2 ? bswap32(value) : value;
}

static uint32_t qspi_exchange(TC4xQspiState *s, unsigned bits)
{
    uint32_t mask = bits == 32 ? UINT32_MAX : (1U << bits) - 1;
    uint32_t value = qspi_permute(s, s->word) & mask, received = 0;

    if (GLOBAL(s) & (1U << 14)) {
        return qspi_permute(s, value);
    }
    if (bits == 16 && ssi_transfer_word(s->bus, value, &received)) {
        return qspi_permute(s, received);
    }
    if (bits % 8) {
        /* SSI models have no bit-count argument; retain word transfers. */
        return qspi_permute(s, ssi_transfer(s->bus, value) & mask);
    }
    for (unsigned i = 0; i < bits; i += 8) {
        unsigned shift = s->word_bacon & (1U << 21) ? bits - i - 8 : i;
        uint8_t byte = value >> shift;
        if (!(s->word_bacon & (1U << 21))) {
            byte = revbit8(byte);
        }
        byte = ssi_transfer(s->bus, byte);
        if (!(s->word_bacon & (1U << 21))) {
            byte = revbit8(byte);
        }
        received |= (uint32_t)byte << shift;
    }
    return qspi_permute(s, received);
}

static void qspi_step(TC4xQspiState *s)
{
    unsigned operation = s->operation;
    qspi_diag(s, "spi-tick", 0, operation);
    s->operation = 0;
    s->clock_operation = 0;
    if (operation == OP_RESET) {
        qspi_kernel_reset(s);
        REG(s, 0xc) &= ~1U;
        REG(s, 0x10) &= ~1U;
        REG(s, 0x14) |= 1 | (s->reset_group_pending << 8);
        s->reset_group_pending = 0;
    } else if (operation == OP_SOFT_RESET) {
        unsigned kind = s->soft_reset;
        s->soft_reset = 0;
        if (kind & 1) {
            qspi_fifo_reset(s);
        }
        if (kind & 2) {
            qspi_regs_reset(s);
        }
    } else if (operation == OP_EXPECT) {
        qspi_event(s, 0x80);
        /* UM 30.3.2.6: keep SLSO asserted and wait for software intervention.
         * The next EXPECT interval reports another timeout; late data can
         * resume the pending block with its remaining length intact. */
    } else if (operation == OP_WORD) {
        unsigned bits = s->word_bits;
        uint32_t received = qspi_exchange(s, bits);
        if (s->rx_count == 8) {
            qspi_event(s, 0x20);
        } else {
            unsigned before = s->rx_count;
            s->rx[(s->rx_head + s->rx_count++) & 7] = received;
            qspi_rx_event(s, before, false);
        }
        REG(s, 0x144) = (REG(s, 0x144) & ~0xffU) | bits;
        if (s->word_move_counter && (REG(s, 0x1b4) >> 16)) {
            uint32_t count = (REG(s, 0x1b4) >> 16) - 1;

            REG(s, 0x1b4) = (REG(s, 0x1b4) & 0xffff) | (count << 16);
            if (count <= 1) {
                qspi_mc_event(s, 1U << (count ? 17 : 21));
            }
        }
        s->word_move_counter = false;
        if (s->word_bacon & (1U << 22)) {
            s->long_remaining -= bits / 8;
            s->block_active = s->long_remaining != 0;
        }
        if (!s->block_active) {
            qspi_phase_event(s, 4);
        }
        s->busy = false;
        if (s->word_bacon & 1) {
            qspi_phase_event(s, 5);
            s->frame_active = false;
            qspi_select(s);
        }
    }
    qspi_publish_status(s);
    qspi_kick(s);
}

/* Timer callbacks clear QEMUTimer.expire_time before dispatch. Keep a
 * derived copy for the first callback event; subsequent events are pending.
 * MMIO can observe elapsed work before the main loop dispatches its timer. */
static void qspi_sync(TC4xQspiState *s, bool callback)
{
    unsigned budget = 256;

    if (s->syncing || (!callback && !timer_pending(s->timer))) {
        return;
    }
    int64_t now = tc4x_peripheral_time_ns();
    s->syncing = true;
    while (budget-- && (callback || timer_pending(s->timer))) {
        int64_t due = callback ? s->deadline : timer_expire_time_ns(s->timer);

        if (due > now) {
            break;
        }
        s->sync_time = due;
        callback = false;
        timer_del(s->timer);
        int64_t previous = tc4x_peripheral_time_enter(due);
        qspi_step(s);
        tc4x_peripheral_time_leave(previous);
    }
    s->syncing = false;
    qspi_publish_status(s);
}

static void qspi_tick(void *opaque)
{
    qspi_sync(opaque, true);
}

static void qspi_coalesce_short(TC4xQspiState *s)
{
    int64_t limit;
    unsigned budget;

    if (!qspi_short_coalesce_ns || qspi_coalescing ||
        (!current_cpu && !qspi_short_any_cpu) || icount_enabled()) {
        return;
    }
    /* A legacy positive SHORT_NS requests bounded catch-up only. A device
     * event must not become visible before its virtual deadline. */
    limit = tc4x_peripheral_time_ns();
    qspi_coalescing = true;
    for (budget = 0; budget < 64; budget++) {
        int64_t due = timer_pending(s->timer) ?
                      timer_expire_time_ns(s->timer) : -1;

        if (due < 0 || due > limit) {
            break;
        }
        timer_del(s->timer);
        int64_t previous = tc4x_peripheral_time_enter(due);
        qspi_step(s);
        tc4x_peripheral_time_leave(previous);
    }
    qspi_coalescing = false;
}

static void qspi_short_bh(void *opaque)
{
    TC4xQspiState *s = opaque;
    bool held = bql_locked();

    if (!held) {
        bql_lock();
    }
    qspi_coalesce_short(s);
    if (!held) {
        bql_unlock();
    }
}

static void qspi_sync_device(void *opaque)
{
    qspi_sync(opaque, false);
}

static uint32_t qspi_status(TC4xQspiState *s)
{
    qspi_publish_status(s);
    return qatomic_read(&s->status_snapshot);
}

static uint32_t qspi_rx_pop(TC4xQspiState *s, bool debug)
{
    uint32_t value = UINT32_MAX;
    if (!s->rx_count) {
        if (!debug) {
            qspi_event(s, 0x40);
        }
    } else {
        value = s->rx[s->rx_head];
        if (!debug) {
            s->rx_head = (s->rx_head + 1) & 7;
            s->rx_count--;
            qspi_rx_event(s, s->rx_count + 1, true);
        }
    }
    qspi_kick(s);
    return value;
}

static uint32_t qspi_mask(hwaddr off)
{
    static const uint32_t accen[] = {
        UINT32_MAX, 0xff, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
    };
    if (off >= 0x40 && off < 0x58) {
        return accen[(off - 0x40) / 4];
    }
    if (off >= 0x120 && off < 0x140) {
        return 0xc0037fff;
    }
    if (off >= 0x158 && off <= 0x1a0) {
        return 0; /* FIFO ports, not configuration registers. */
    }
    switch (off) {
    case 0: return 9;
    case 4: return 0x0f000000;
    case 8: case 0x14: case 0x118: case 0x150: return 0;
    case 0xc: return 0xf01;
    case 0x10: return 1;
    case 0x20: case 0x24: return 0x7fff0007;
    case 0x104: return 0x7777;
    case 0x110: return 0x3ffffeff;
    case 0x114: case 0x148: return UINT32_MAX;
    case 0x140: return 0x9fff;
    case 0x144: return 0x50000000;
    case 0x154: case 0x1b4: return 0xffff;
    case 0x1b8: return 0xc011003f;
    case 0x1bc: return 0xf000ffff;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-qspi: register 0x%" HWADDR_PRIx
                      " not implemented\n", off);
        return 0;
    }
}

static bool qspi_access_allowed(TC4xQspiState *s, hwaddr off,
                                MemTxAttrs attrs, bool write)
{
    /* UM table 1239: protection configuration is outside its own APU. */
    if (off == 0x20 || off == 0x24) {
        return !write || !attrs.user;
    }
    if (off >= 0x40 && off < 0x58) {
        return !write || (!attrs.user &&
                         tricore_prot_unlocked(REG(s, 0x24), attrs));
    }
    if (!tricore_apu_allowed(&REG(s, 0x40), attrs, write)) {
        return false;
    }
    if (!write) {
        return true;
    }
    if (off == 8 || off == 0x14 || off == 0x118 ||
        (off >= 0x180 && off <= 0x1a0)) {
        return false;
    }
    if (off == 0 || off == 0xc || off == 0x10) {
        return !attrs.user && tricore_prot_unlocked(REG(s, 0x20), attrs);
    }
    if (off == 4 || off == 0x104 || off == 0x110 || off == 0x114 ||
        (off >= 0x120 && off < 0x140) || off == 0x148) {
        return !attrs.user;
    }
    return true;
}

/* Bounded single-TCG diagnostic, printed only on normal exit. */
static uint64_t qspi_poll_counts[8][128];
static uint32_t qspi_poll_value[8][128], qspi_poll_pc[8][128];
static uint32_t qspi_poll_global[8][128], qspi_poll_state[8][128];
static void qspi_poll_dump(void)
{
    for (unsigned n = 0; n < 8; n++) {
        for (unsigned off = 0; off < 128; off++) {
            if (qspi_poll_counts[n][off]) {
                fprintf(stderr, "QSPIPOLL n=%u off=%03x reads=%" PRIu64
                        " value=%08x pc=%08x global=%08x state=%08x\n", n, off * 4,
                        qspi_poll_counts[n][off], qspi_poll_value[n][off], qspi_poll_pc[n][off],
                        qspi_poll_global[n][off], qspi_poll_state[n][off]);
            }
        }
    }
}
static void qspi_poll_record(TC4xQspiState *s, hwaddr off, uint32_t value)
{
    static int enabled = -1;
    unsigned n, index = off / 4;
    if (enabled == -1) {
        enabled = getenv("TC4X_QSPI_COUNTS") != NULL;
        if (enabled) { atexit(qspi_poll_dump); }
    }
    if (!enabled || !current_cpu || TRICORE_CPU(current_cpu)->env.CORE_ID != 0 ||
        !s->bus_name || strlen(s->bus_name) != 5 ||
        strncmp(s->bus_name, "qspi", 4) || index >= 128) { return; }
    n = s->bus_name[4] - '0';
    if (n >= 8) { return; }
    qspi_poll_counts[n][index]++;
    if ((qspi_poll_counts[n][index] & 65535) == 1) {
        qspi_poll_value[n][index] = value;
        qspi_poll_pc[n][index] = TRICORE_CPU(current_cpu)->env.PC;
        qspi_poll_global[n][index] = GLOBAL(s);
        qspi_poll_state[n][index] = s->busy | (s->rx_count << 8) | (s->tx_count << 16);
    }
}

/* Before answering a guest register read, let already-due device work (SRC
 * routing, DMA phases) become visible first. Device timers are dispatched by
 * the main loop and the per-vCPU timer assist, which can run tens of
 * microseconds late under global-lock contention. A guest driver that polls a
 * transfer-complete bit in a bounded loop (CIP4100B's SPI driver polls
 * Spi_GetSequenceResult at most 100 times, about 84 us) then abandons the
 * transfer and reuses its stack buffer, after which a late DMA write-back can
 * overwrite live data. Flushing due work here keeps guest-visible completion on
 * its scheduled deadline; the same intent as tc4x_stm.c's
 * stm_sync_elapsed_devices().
 *
 * Enabled by default; set TC4X_QSPI_SYNC_DUE=0 for the previous behaviour.
 * Due RX DMA may read this same QSPI. Dispatch happens before the outer
 * read observes or mutates any register/FIFO state, so temporarily leave its
 * IO guard here. Each nested transaction retains its own normal guard. Restore
 * the outer guard before qspi_sync/register access; never disable it for the
 * whole MemoryRegion. Otherwise a legitimate RX read can fail with
 * MEMTX_ACCESS_ERROR and permanently stop the DMA channel.
 * The TLS dispatch flag prevents recursive timer dispatch by nested reads. */
static bool qspi_sync_due_setting(void)
{
    const char *setting = getenv("TC4X_QSPI_SYNC_DUE");

    return !(setting && setting[0] == '0' && setting[1] == '\0');
}

static void qspi_sync_due_devices(TC4xQspiState *s)
{
    static __thread bool dispatching;
    static int enabled = -1;

    if (enabled < 0) {
        enabled = qspi_sync_due_setting();
    }
    if (!enabled || !current_cpu || dispatching || icount_enabled() ||
        !qemu_clock_expired(QEMU_CLOCK_VIRTUAL)) {
        return;
    }
    BQL_LOCK_GUARD();
    MemReentrancyGuard *guard = &DEVICE(s)->mem_reentrancy_guard;
    bool guarded = guard->engaged_in_io;
    static int allow_presync = -1;

    if (allow_presync < 0) {
        const char *setting = getenv("TC4X_QSPI_PRESYNC_GUARD");
        allow_presync = !(setting && !strcmp(setting, "0"));
    }
    dispatching = true;
    if (allow_presync) {
        guard->engaged_in_io = false;
    }
    if (qspi_sync_device_only) {
        tc4x_peripheral_sync_due();
    } else {
        qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
    }
    guard->engaged_in_io = guarded;
    dispatching = false;
}

static MemTxResult qspi_read_locked(void *opaque, hwaddr offset,
                                    uint64_t *result, unsigned size,
                                    MemTxAttrs attrs)
{
    TC4xQspiState *s = opaque;

    qspi_sync_due_devices(s);
    qspi_sync(s, false);
    hwaddr off = offset & ~3ULL;
    uint32_t value;
    if (!qspi_access_allowed(s, off, attrs, false)) {
        return MEMTX_ERROR;
    }
    if (off >= 0x180 && off <= 0x1a0) {
        bool peek = off == 0x1a0 || tricore_is_cerberus(attrs);

        /* Cerberus FIFO inspection preserves content and pointers (UM p5402).
         * Its APU permissions are still checked before any register access. */
        if (!peek && !s->rx_count) {
            qemu_log_mask(LOG_GUEST_ERROR,
                "tc4x-qspi: RX underflow %s tag=%u pid=%02x user=%u "
                "offset=%03" HWADDR_PRIx " size=%u global=%08x config=%08x "
                "bacon=%08x busy=%u tx=%u time=%" PRId64 "\n",
                s->bus_name ? s->bus_name : "qspi", attrs.requester_id,
                attrs.pid, attrs.user, off, size, GLOBAL(s), CONFIG(s),
                BACON(s), s->busy, s->tx_count,
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        value = qspi_rx_pop(s, peek);
    } else if (off == 0x140) {
        value = qspi_status(s);
    } else if (off == 0x154) {
        value = REG(s, off) & 0xffff;
        if ((BACON(s) & (1U << 22)) && !((BACON(s) >> 23) & 31) &&
            s->long_remaining) {
            value |= (s->long_remaining - 1) << 16;
        }
    } else {
        qspi_mask(off);
        value = off == 8 ? QSPI_ID : REG(s, off);
    }
    qspi_diag(s, "spi-read", off, value);
    qspi_poll_record(s, off, value);
    *result = value >> ((offset & 3) * 8);
    return MEMTX_OK;
}

static bool qspi_tx_push(TC4xQspiState *s, uint32_t value, bool config)
{
    if (s->tx_count == 8) {
        qspi_event(s, 8);
        return false;
    } else {
        unsigned pos = (s->tx_head + s->tx_count++) & 7;
        s->tx[pos] = value;
        s->tx_config[pos] = config;
        qspi_tx_event(s, s->tx_count - 1, true);
        return true;
    }
}

static void qspi_mix_push(TC4xQspiState *s, uint32_t value)
{
    bool short_repeat = s->mix_valid && !(s->mix_bacon & (1U << 22)) &&
                        ((s->mix_bacon >> 23) & 31) <= 15;
    bool config = short_repeat ? (value >> 16) != 0 : !s->mix_remaining;

    if (s->tx_count == 8) {
        qspi_event(s, 8);
        return;
    }
    if ((REG(s, 0x1b8) & (1U << 31)) || (GLOBAL(s) & (1U << 28))) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "tc4x-qspi: counted/triggered mode via MIXENTRY\n");
        qspi_event(s, 2);
        return;
    }
    if (config && (value & (1U << 22)) && !((value >> 23) & 31)) {
        /* UM 30.3.5: XXL requires BACONENTRY/DATAENTRY, not MIXENTRY. */
        qemu_log_mask(LOG_GUEST_ERROR, "tc4x-qspi: XXL via MIXENTRY\n");
        qspi_event(s, 2);
        return;
    }
    if (!qspi_tx_push(s, value, config)) {
        return;
    }
    /* Decode at the FIFO input: queued BACON has not reached the output yet. */
    if (config) {
        unsigned length = ((value >> 23) & 31) + 1;

        s->mix_bacon = value;
        s->mix_valid = true;
        s->mix_remaining = (value & (1U << 22)) ? DIV_ROUND_UP(length, 4) : 1;
    } else if (s->mix_remaining) {
        s->mix_remaining--;
    }
}

static MemTxResult qspi_write_locked(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size,
                                     MemTxAttrs attrs)
{
    TC4xQspiState *s = opaque;
    hwaddr off = offset & ~3ULL;
    unsigned phase_class = off == 0x15c ? 1 :
                           (off >= 0x160 && off < 0x180) ? 2 :
                           off == 0x140 ? 3 : 0;
    int64_t phase_last = qspi_phase_stats_enabled ? qspi_thread_cpu_ns() : 0;

    if (qspi_phase_stats_enabled) {
        qspi_phase_calls[phase_class]++;
    }
    qspi_sync(s, false);
    qspi_phase_mark(&phase_last, phase_class, 0);
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;
    uint32_t mask = qspi_mask(off) & lanes;
    uint32_t old = REG(s, off);

    qspi_diag(s, "spi-write", off, value);
    if (!qspi_access_allowed(s, off, attrs, true)) {
        return MEMTX_ERROR;
    }
    qspi_phase_mark(&phase_last, phase_class, 1);
    if (off == 0x20 || off == 0x24) {
        /* These PROTs have no word-only marking. Preserve untouched lanes
         * before validating the complete state/owner update. */
        uint32_t merged = (old & ~lanes) | ((value << shift) & lanes);

        return tricore_prot_write(&REG(s, off), merged, attrs) ?
               MEMTX_OK : MEMTX_ERROR;
    }
    value <<= shift;
    if (off >= 0x160 && off < 0x180) {
        qspi_tx_push(s, value, false);
    } else {
        switch (off) {
        case 0:
            REG(s, 0) = (old & ~mask) | (value & mask);
            if (!(REG(s, 0) & 1)) {
                REG(s, 0) &= ~2U;
            }
            break;
        case 4:
            if (value & (1U << 28)) {
                REG(s, 4) = (old & ~mask) | (value & mask);
            }
            break;
        case 0xc:
            REG(s, off) = (old & (1 | ~mask)) | (value & mask);
            break;
        case 0x10:
            REG(s, off) |= value & 1;
            if (value & (1U << 31)) {
                REG(s, 0x14) = 0;
            }
            break;
        case 0x110:
            GLOBAL(s) = (old & ~mask) | (value & mask);
            if (value >> 30) {
                s->soft_reset = value >> 30;
            }
            break;
        case 0x114:
            CONFIG(s) = (old & ~mask) | (value & mask);
            break;
        case 0x140:
            qspi_event(s, value & 0x9fff);
            break;
        case 0x150:
            FLAGS(s) &= ~(value & 0x9fff);
            break;
        case 0x158:
            qspi_mix_push(s, value);
            break;
        case 0x15c:
            qspi_tx_push(s, value, true);
            break;
        case 0x1b8:
            REG(s, off) = (old & ~mask) | (value & mask);
            if (value & (1U << 18)) {
                REG(s, off) &= ~(1U << 17);
            }
            if (value & (1U << 22)) {
                REG(s, off) &= ~(1U << 21);
            }
            qspi_mc_event(s, (value >> 2) & 0x00220000);
            break;
        default:
            REG(s, off) = (old & ~mask) | (value & mask);
            break;
        }
    }
    if (off == 0x148) {
        qspi_select(s);
    }
    qspi_phase_mark(&phase_last, phase_class, 2);
    qspi_kick(s);
    qspi_phase_mark(&phase_last, phase_class, 3);
    if (!qspi_short_bh_enabled) {
        qspi_coalesce_short(s);
    }
    qspi_phase_mark(&phase_last, phase_class, 4);
    qspi_publish_status(s);
    qspi_phase_mark(&phase_last, phase_class, 5);
    return MEMTX_OK;
}

static void qspi_clock_changed(void *opaque, ClockEvent event)
{
    TC4xQspiState *s = opaque;

    if (event == ClockPreUpdate) {
        qspi_sync(s, false);
        qspi_timer_stop(s);
    } else {
        s->operation = 0;
        qspi_kick(s);
    }
    qspi_publish_status(s);
}

static void qspi_trigger(void *opaque, int input, int level)
{
    TC4xQspiState *s = opaque;
    bool rising = level && !s->trigger_level[input];

    s->trigger_level[input] = level;
    if (!rising || !(GLOBAL(s) & (1U << 28)) ||
        input != !!(CONFIG(s) & (1U << 14)) ||
        (REG(s, 0) & 2) || !(GLOBAL(s) & (1U << 29)) ||
        !clock_get(s->fspb) || !clock_get(s->fqspi)) {
        return;
    }
    if (!(GLOBAL(s) & (1U << 24)) || s->busy || s->frame_active ||
        s->soft_reset || s->operation == OP_RESET || s->trigger_pending ||
        !s->tx_count) {
        qspi_event(s, 4); /* Trigger Ignored, ERRORFLAGS.BEN in master mode. */
    } else {
        s->trigger_pending = true;
        qspi_kick(s);
        qspi_coalesce_short(s);
        if (s->trigger_pending && !s->tx_count) {
            /* A configuration-only FIFO does not supply a triggered word. */
            s->trigger_pending = false;
            qspi_event(s, 4);
        }
    }
    qspi_publish_status(s);
}

static void qspi_reset_group(void *opaque, int group, int level)
{
    TC4xQspiState *s = opaque;
    uint8_t bit = 1u << group;
    bool rising = level && !(s->reset_group_level & bit);

    s->reset_group_level = (s->reset_group_level & ~bit) | (level ? bit : 0);
    if (rising && (REG(s, 0xc) & (bit << 8))) {
        s->reset_group_pending |= bit;
        qspi_kick(s);
    }
    qspi_publish_status(s);
}

static void qspi_reset(DeviceState *dev)
{
    TC4xQspiState *s = TC4X_QSPI(dev);

    /* Command-line SSI peripherals are realized after the controller. */
    for (unsigned i = 0; i < 16; i++) {
        DeviceState *peripheral = ssi_get_cs(s->bus, i);

        if (peripheral && !qdev_get_gpio_out_connector(dev, "cs", i) &&
            object_property_find(OBJECT(peripheral), SSI_GPIO_CS "[0]")) {
            qdev_connect_gpio_out_named(dev, "cs", i,
                qdev_get_gpio_in_named(peripheral, SSI_GPIO_CS, 0));
        }
    }
    memset(s->regs, 0, sizeof(s->regs));
    REG(s, 0) = 3;
    REG(s, 0x40) = 0x10000003;
    REG(s, 0x48) = UINT32_MAX;
    REG(s, 0x4c) = 0xff;
    REG(s, 0x50) = REG(s, 0x54) = 0x00ff00ff;
    s->active_cs = 0;
    memset(s->trigger_level, 0, sizeof(s->trigger_level));
    s->reset_group_pending = s->reset_group_level = 0;
    qspi_kernel_reset(s);
}

static const MemoryRegionOps qspi_ops = {
    .read_with_attrs = qspi_read, .write_with_attrs = qspi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void qspi_init_done(void *opaque, int n, int level)
{
    TC4xQspiState *s = TC4X_QSPI(opaque);
    uint32_t *prot[] = { &REG(s, 0x20), &REG(s, 0x24) };

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(prot); i++) {
            if (!(*prot[i] & 7)) {
                *prot[i] |= 6;
            }
        }
    }
}

static void qspi_init(Object *obj)
{
    TC4xQspiState *s = TC4X_QSPI(obj);
    s->local_io = qspi_local_io_enabled;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, qspi_tick, s);
    if (qspi_short_bh_enabled) {
        s->short_bh = aio_bh_new(qemu_get_aio_context(), qspi_short_bh, s);
    }
    s->fspb = qdev_init_clock_in(DEVICE(s), "fspb", qspi_clock_changed,
                                 s, ClockPreUpdate | ClockUpdate);
    s->fqspi = qdev_init_clock_in(DEVICE(s), "fqspi", qspi_clock_changed,
                                  s, ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &qspi_ops, s, TYPE_TC4X_QSPI, 0x200);
    if (s->local_io) {
        memory_region_enable_lockless_io(&s->mmio);
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned i = 0; i < 5; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
    qdev_init_gpio_in_named(DEVICE(obj), qspi_init_done,
                            "init-done", 1);
    qdev_init_gpio_out_named(DEVICE(s), s->cs, "cs", 16);
    qdev_init_gpio_in_named(DEVICE(s), qspi_trigger, "trigger", 2);
    qdev_init_gpio_in_named(DEVICE(s), qspi_reset_group, "reset-group", 4);
}

static void qspi_realize(DeviceState *dev, Error **errp)
{
    TC4xQspiState *s = TC4X_QSPI(dev);
    s->bus = ssi_create_bus(dev, s->bus_name);
    tc4x_peripheral_sync_register(s, qspi_sync_device);
}

static void qspi_finalize(Object *obj)
{
    TC4xQspiState *s = TC4X_QSPI(obj);

    tc4x_peripheral_sync_unregister(s);
    if (s->short_bh) {
        qemu_bh_delete(s->short_bh);
    }
    timer_free(s->timer);
}

static int qspi_post_load(void *opaque, int version_id)
{
    TC4xQspiState *s = opaque;

    qspi_publish_status(s);
    s->deadline = timer_expire_time_ns(s->timer);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (version_id < 2) {
        s->word_bits = MAX(2, ((s->word_bacon >> 23) & 31) + 1);
    }
    if (version_id < 3) {
        s->mix_bacon = 0;
        s->mix_remaining = 0;
        s->mix_valid = false;
    }
    if (version_id < 4) {
        s->word_move_counter = false;
    }
    if (version_id < 5) {
        s->trigger_pending = false;
        memset(s->trigger_level, 0, sizeof(s->trigger_level));
    }
    if (version_id < 6 && (REG(s, 0x14) & 1)) {
        /* Legacy models left completed request bits set until STATCLR.
         * Normalize them instead of replaying that reset after migration. */
        REG(s, 0xc) &= ~1U;
        REG(s, 0x10) &= ~1U;
    }
    if (s->tx_head >= 8 || s->rx_head >= 8 || s->tx_count > 8 ||
        s->rx_count > 8 || s->active_cs >= 16 ||
        s->operation > OP_SOFT_RESET || s->soft_reset > 3 ||
        s->long_remaining > 65536 || s->word_bits > 32 ||
        s->mix_remaining > 8 || s->reset_group_pending > 15 ||
        s->reset_group_level > 15) {
        return -EINVAL;
    }
    if (!s->clock_operation && timer_pending(s->timer) &&
        (s->operation == OP_WORD || s->operation == OP_EXPECT)) {
        /* Older streams carry the timer deadline, but no fractional cycles.
         * Recover its remaining duration before a later clock change. Old
         * streams saved while gated cannot recover progress already lost. */
        uint64_t deadline = timer_expire_time_ns(s->timer);
        uint64_t ns = deadline > now ? deadline - now : 0;
        uint64_t lo = ns << 32, hi = ns >> 32, fraction;

        s->clock_period = clock_get(s->fqspi);
        if (!s->clock_period || hi >= s->clock_period) {
            return -EINVAL;
        }
        fraction = divu128(&lo, &hi, s->clock_period);
        s->clock_remaining = lo + !!fraction;
        s->clock_fraction = fraction ? s->clock_period - fraction : 0;
        s->clock_epoch = now;
        s->clock_operation = s->operation;
    }
    if (s->clock_operation &&
        ((s->clock_operation != OP_WORD && s->clock_operation != OP_EXPECT) ||
         !s->clock_period || s->clock_remaining > (1ULL << 29) ||
         s->clock_fraction >= s->clock_period ||
         (!s->clock_remaining && s->clock_fraction) ||
         s->clock_epoch < 0 || s->clock_epoch > now ||
         (timer_pending(s->timer) && s->operation != s->clock_operation))) {
        return -EINVAL;
    }
    qspi_select(s);
    /* Legacy streams stored sticky flag levels. Requests are event strobes;
     * the IR separately restores any request that has not been serviced. */
    memset(s->irq_level, 0, sizeof(s->irq_level));
    for (unsigned i = 0; i < 5; i++) {
        qemu_irq_lower(s->irq[i]);
    }
    qspi_kick(s);
    return 0;
}

static int qspi_pre_load(void *opaque)
{
    TC4xQspiState *s = opaque;

    s->reset_group_pending = s->reset_group_level = 0;
    s->clock_operation = 0;
    return 0;
}

static bool qspi_reset_group_needed(void *opaque)
{
    TC4xQspiState *s = opaque;

    return s->reset_group_pending || s->reset_group_level;
}

static const VMStateDescription vmstate_qspi_reset_group = {
    .name = "tc4x-qspi/reset-group", .version_id = 1, .minimum_version_id = 1,
    .needed = qspi_reset_group_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(reset_group_pending, TC4xQspiState),
        VMSTATE_UINT8(reset_group_level, TC4xQspiState),
        VMSTATE_END_OF_LIST()
    },
};

static bool qspi_clock_progress_needed(void *opaque)
{
    return TC4X_QSPI(opaque)->clock_operation != 0;
}

static const VMStateDescription vmstate_qspi_clock_progress = {
    .name = "tc4x-qspi/clock-progress", .version_id = 1, .minimum_version_id = 1,
    .needed = qspi_clock_progress_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(clock_remaining, TC4xQspiState),
        VMSTATE_UINT64(clock_fraction, TC4xQspiState),
        VMSTATE_UINT64(clock_period, TC4xQspiState),
        VMSTATE_INT64(clock_epoch, TC4xQspiState),
        VMSTATE_UINT8(clock_operation, TC4xQspiState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_qspi = {
    .name = TYPE_TC4X_QSPI, .version_id = 6, .minimum_version_id = 1,
    .pre_load = qspi_pre_load,
    .post_load = qspi_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fspb, TC4xQspiState),
        VMSTATE_CLOCK(fqspi, TC4xQspiState),
        VMSTATE_TIMER_PTR(timer, TC4xQspiState),
        VMSTATE_UINT32_ARRAY(regs, TC4xQspiState, 0x200 / 4),
        VMSTATE_UINT32_ARRAY(tx, TC4xQspiState, 8),
        VMSTATE_UINT32_ARRAY(rx, TC4xQspiState, 8),
        VMSTATE_BOOL_ARRAY(tx_config, TC4xQspiState, 8),
        VMSTATE_BOOL_ARRAY(irq_level, TC4xQspiState, 5),
        VMSTATE_UINT32(word, TC4xQspiState),
        VMSTATE_UINT32(word_bacon, TC4xQspiState),
        VMSTATE_UINT8(tx_head, TC4xQspiState),
        VMSTATE_UINT8(tx_count, TC4xQspiState),
        VMSTATE_UINT8(rx_head, TC4xQspiState),
        VMSTATE_UINT8(rx_count, TC4xQspiState),
        VMSTATE_UINT8(operation, TC4xQspiState),
        VMSTATE_UINT8(active_cs, TC4xQspiState),
        VMSTATE_UINT8(soft_reset, TC4xQspiState),
        VMSTATE_BOOL(busy, TC4xQspiState),
        VMSTATE_BOOL(frame_active, TC4xQspiState),
        VMSTATE_UINT32_V(long_remaining, TC4xQspiState, 2),
        VMSTATE_UINT8_V(word_bits, TC4xQspiState, 2),
        VMSTATE_BOOL_V(block_active, TC4xQspiState, 2),
        VMSTATE_UINT32_V(mix_bacon, TC4xQspiState, 3),
        VMSTATE_UINT8_V(mix_remaining, TC4xQspiState, 3),
        VMSTATE_BOOL_V(mix_valid, TC4xQspiState, 3),
        VMSTATE_BOOL_V(word_move_counter, TC4xQspiState, 4),
        VMSTATE_BOOL_V(trigger_pending, TC4xQspiState, 5),
        VMSTATE_BOOL_ARRAY_V(trigger_level, TC4xQspiState, 2, 5),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_qspi_reset_group, &vmstate_qspi_clock_progress, NULL
    },
};

static const Property qspi_properties[] = {
    DEFINE_PROP_STRING("bus-name", TC4xQspiState, bus_name),
};

static void qspi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = qspi_realize;
    dc->vmsd = &vmstate_qspi;
    device_class_set_props(dc, qspi_properties);
    device_class_set_legacy_reset(dc, qspi_reset);
}

static const TypeInfo qspi_info = {
    .name = TYPE_TC4X_QSPI, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xQspiState), .instance_init = qspi_init,
    .instance_finalize = qspi_finalize, .class_init = qspi_class_init,
};

static void qspi_register_types(void)
{
    type_register_static(&qspi_info);
}
type_init(qspi_register_types)
