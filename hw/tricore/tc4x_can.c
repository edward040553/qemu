/*
 * TC4Z MCMCAN: four M_CAN nodes, native message RAM and interrupt groups.
 * References: TC4Zx IfxCan SFR, TC4Dx UM v1.1 chapter 21, Bosch M_CAN 3.3.
 * Frame transport is functional, not a CAN bit-level electrical simulation.
 * Nominal-bit-time counters, node timestamps and functional TSU captures;
 * CRE routing and message RAM access protection are incomplete.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "hw/tricore/tc4x_can.h"
#include "tc4x_can_time.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define REG(s, off) ((s)->regs[(off) / 4])
#define NR(n, off) REG((n)->module, 0x100 + (n)->index * 0x400 + (off))
#define CR(n, off) NR(n, 0x100 + (off))
#define IR(n) CR(n, 0x50)
#define CCCR(n) CR(n, 0x18)
#define TXBRP(n) CR(n, 0xcc)
#define INIT 1U
#define CCE 2U
#define MRAF (1U << 17)
#define RINIT (1U << 29)
#define RBUSY (1U << 28)
#define RX_EVENTS ((1U << 19) | (1U << 4) | 1U)
#define RX_TE (1U << 23)
#define RX_TEIE (1U << 22)
#define CAN_DIAG_MODULES 5
#define CAN_DIAG_NODES 4
#define CAN_DIAG_CHANNELS (CAN_DIAG_MODULES * CAN_DIAG_NODES)
#define CAN_DIAG_REG_BUCKETS 256

static bool can_irq_stats;
static struct {
    uint64_t calls;
    uint64_t line_changes;
    uint64_t pulse_edges;
    uint64_t set_irqs;
    uint64_t wall_ns;
    uint64_t thread_ns;
    uint64_t max_call_ns;
} can_irq_stat;

static bool can_diag_enabled;
static struct {
    uint64_t start_bitmap;
    uint64_t edge_bitmap;
    uint64_t start_count[CAN_DIAG_CHANNELS];
    uint64_t edge_count[CAN_DIAG_CHANNELS];
    uint64_t reads[CAN_DIAG_CHANNELS][CAN_DIAG_REG_BUCKETS];
    uint64_t writes[CAN_DIAG_CHANNELS][CAN_DIAG_REG_BUCKETS];
    bool running[CAN_DIAG_CHANNELS];
} can_diag;

static int can_diag_channel(const TC4xCanNode *n)
{
    TC4xCanState *s = n->module;

    if (s->diag_id >= CAN_DIAG_MODULES || n->index >= CAN_DIAG_NODES) {
        return -1;
    }
    return s->diag_id * CAN_DIAG_NODES + n->index;
}

static void can_diag_register(const TC4xCanNode *n, unsigned off, bool write)
{
    int channel;

    if (!can_diag_enabled || off < 0x100 || off >= 0x500) {
        return;
    }
    channel = can_diag_channel(n);
    if (channel < 0) {
        return;
    }
    unsigned bucket = (off - 0x100) / 4;
    if (write) {
        can_diag.writes[channel][bucket]++;
    } else {
        can_diag.reads[channel][bucket]++;
    }
}

static void can_diag_state(const TC4xCanNode *n, bool running)
{
    int channel;

    if (!can_diag_enabled) {
        return;
    }
    channel = can_diag_channel(n);
    if (channel < 0 || can_diag.running[channel] == running) {
        return;
    }
    can_diag.running[channel] = running;
    can_diag.edge_bitmap |= 1ULL << channel;
    can_diag.edge_count[channel]++;
}

static void can_diag_frame(const TC4xCanNode *n)
{
    int channel;

    if (!can_diag_enabled) {
        return;
    }
    channel = can_diag_channel(n);
    if (channel < 0) {
        return;
    }
    can_diag.start_bitmap |= 1ULL << channel;
    can_diag.start_count[channel]++;
}

static void can_diag_dump(void)
{
    fprintf(stderr,
            "CANSTART bitmap=%05" PRIx64 " channels=",
            can_diag.start_bitmap);
    for (unsigned channel = 0; channel < CAN_DIAG_CHANNELS; channel++) {
        fprintf(stderr, "%s%c", channel ? "," : "",
                can_diag.start_count[channel] ? '1' : '0');
    }
    fprintf(stderr, "\nCANEDGE bitmap=%05" PRIx64 " channels=",
            can_diag.edge_bitmap);
    for (unsigned channel = 0; channel < CAN_DIAG_CHANNELS; channel++) {
        fprintf(stderr, "%s%c", channel ? "," : "",
                can_diag.edge_count[channel] ? '1' : '0');
    }
    fprintf(stderr, "\n");
    for (unsigned module = 0; module < CAN_DIAG_MODULES; module++) {
        for (unsigned node = 0; node < CAN_DIAG_NODES; node++) {
            unsigned channel = module * CAN_DIAG_NODES + node;

            for (unsigned bucket = 0; bucket < CAN_DIAG_REG_BUCKETS;
                 bucket++) {
                if (!can_diag.reads[channel][bucket] &&
                    !can_diag.writes[channel][bucket]) {
                    continue;
                }
                fprintf(stderr,
                        "MCANHIST module=%u node=%u off=%03x reads=%" PRIu64
                        " writes=%" PRIu64 "\n",
                        module, node, 0x100 + bucket * 4,
                        can_diag.reads[channel][bucket],
                        can_diag.writes[channel][bucket]);
            }
        }
    }
}

static void can_irq_stats_dump(void)
{
    fprintf(stderr, "CANIRQSTAT calls=%" PRIu64 " line_changes=%" PRIu64
            " pulse_edges=%" PRIu64 " set_irqs=%" PRIu64
            " wall_ms=%" PRIu64 " thread_ms=%" PRIu64
            " max_call_us=%" PRIu64 "\n",
            can_irq_stat.calls, can_irq_stat.line_changes,
            can_irq_stat.pulse_edges, can_irq_stat.set_irqs,
            can_irq_stat.wall_ns / 1000000,
            can_irq_stat.thread_ns / 1000000,
            can_irq_stat.max_call_ns / 1000);
}

static void __attribute__((constructor)) can_irq_stats_init(void)
{
    can_irq_stats = getenv("TC4X_CAN_IRQ_STATS") != NULL;
    if (can_irq_stats) {
        atexit(can_irq_stats_dump);
    }
    can_diag_enabled = getenv("TC4X_CAN_DIAGNOSTICS") != NULL;
    if (can_diag_enabled) {
        atexit(can_diag_dump);
    }
}

static int64_t can_irq_clock_ns(clockid_t clock_id)
{
    struct timespec ts;

    clock_gettime(clock_id, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void can_kick(TC4xCanNode *n);
static void can_tx_pause(TC4xCanNode *n);
static void can_fifo_status(TC4xCanNode *n);
static void can_counter_schedule(TC4xCanNode *n);

static uint32_t can_error_levels(TC4xCanNode *n)
{
    uint32_t ecr = CR(n, 0x40);
    unsigned tec = ecr & 255;
    unsigned rec = (ecr & 0x8000) ? 128 : (ecr >> 8) & 127;

    return ((tec >= 128 || rec >= 128) ? 0x20 : 0) |
           ((tec >= 96 || rec >= 96) ? 0x40 : 0);
}

static void can_update_error_levels(TC4xCanNode *n)
{
    uint32_t old = CR(n, 0x44) & 0x60;
    uint32_t levels = can_error_levels(n);

    CR(n, 0x44) = (CR(n, 0x44) & ~0x60U) | levels;
    /* UM 21.7.78: EP/EW interrupt flags indicate either direction of a
     * status change, rather than continuously reflecting the level. */
    IR(n) |= (old ^ levels) << 18;
}

static const uint8_t element_size[] = { 8, 12, 16, 20, 24, 32, 48, 64 };
/* Index is the corresponding INTRSIG bit; routing uses G1INTR then G0INTR. */
static const uint32_t interrupt_groups[16] = {
    1U << 19, 1U << 6, 1U << 2, 1U << 4, 1U << 0, 1U << 18,
    1U << 11, (1U << 9) | (1U << 10),
    (1U << 12) | (1U << 14), 1U << 8,
    (1U << 1) | (1U << 5) | (1U << 13),
    (1U << 3) | (1U << 7) | (1U << 15) | (1U << 16) |
    (1U << 23) | (1U << 24),
    MRAF | (1U << 26), 1U << 22, 1U << 25,
    (1U << 27) | (1U << 28),
};

static void can_irqs(TC4xCanState *s)
{
    uint16_t levels = 0;
    uint16_t pulses = 0;
    uint64_t line_changes = 0;
    uint64_t pulse_edges = 0;
    int64_t wall_start = can_irq_stats ?
        can_irq_clock_ns(CLOCK_MONOTONIC) : 0;
    int64_t thread_start = can_irq_stats ?
        can_irq_clock_ns(CLOCK_THREAD_CPUTIME_ID) : 0;
    for (unsigned i = 0; i < 4; i++) {
        TC4xCanNode *n = &s->node[i];
        uint32_t pending = IR(n) & CR(n, 0x54);
        bool timeout = (NR(n, 0x48) & (RX_TE | RX_TEIE)) ==
                       (RX_TE | RX_TEIE);
        uint64_t enabled = pending | ((uint64_t)timeout << 32);
        uint64_t rising = enabled & ~s->irq_pending[i];
        uint32_t received = pending & RX_EVENTS;
        s->irq_pending[i] = enabled;
        /* RXTOUT observes enabled receive flags, including FIFO0/1 (UM 21.4.3.5).
         * Clearing them halfway through the interval permits the next edge.
         */
        if (n->rx_timeout_count && (received & ~n->rx_timeout_pending)) {
            n->rx_timeout_count = NR(n, 0x48) & 0xffff;
            n->rx_timeout_fraction = 0;
            can_counter_schedule(n);
        }
        n->rx_timeout_pending = received;
        NR(n, 0x28) = 0;
        for (unsigned g = 0; g < 16; g++) {
            bool timer_event = g == 5 && (NR(n, 0x48) & RX_TE);
            if ((IR(n) & interrupt_groups[g]) || timer_event) {
                NR(n, 0x28) |= 1U << g;
            }
            if ((pending & interrupt_groups[g]) ||
                (timer_event && (NR(n, 0x48) & RX_TEIE))) {
                /* TC3xx exposes the per-node group routing in the node add-on
                 * registers GRINT1/GRINT2 (local +0x18 / +0x14): four bits per
                 * interrupt group selecting one of the module's 16 SRE lines
                 * (the VectorCP image routes everything to line 2 = CANx_INT2).
                 * The TC4x layout keeps the same fields at +0x30 / +0x2c. */
                uint32_t route = s->tc39x_layout ?
                    NR(n, g < 8 ? 0x18 : 0x14) : NR(n, g < 8 ? 0x30 : 0x2c);
                uint16_t line = 1U << ((route >> ((g % 8) * 4)) & 15);
                levels |= line;
                if ((rising & interrupt_groups[g]) ||
                    (g == 5 && (rising & (1ULL << 32)))) {
                    pulses |= line;
                }
            }
        }
    }
    for (unsigned i = 0; i < 16; i++) {
        bool level = (levels >> i) & 1;
        /* UM 21.4.3.2, Fig. 368: individual enabled events generate
         * pulses before sharing an SRC line. An uncleared alert must not
         * suppress a new watermark/full request on that same line.
         * Unchanged flags and unrelated MMIO accesses generate no request.
         * The router suppresses pin restoration during migration.
         */
        if (level != s->irq_level[i] || (pulses & (1U << i))) {
            s->irq_level[i] = level;
            qemu_set_irq(s->irq[i], level);
            line_changes++;
            if (pulses & (1U << i)) {
                pulse_edges++;
            }
        }
    }
    if (can_irq_stats) {
        int64_t wall_end = can_irq_clock_ns(CLOCK_MONOTONIC);
        int64_t thread_end = can_irq_clock_ns(CLOCK_THREAD_CPUTIME_ID);
        uint64_t call_ns = wall_end - wall_start;

        __atomic_add_fetch(&can_irq_stat.calls, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&can_irq_stat.line_changes, line_changes,
                           __ATOMIC_RELAXED);
        __atomic_add_fetch(&can_irq_stat.pulse_edges, pulse_edges,
                           __ATOMIC_RELAXED);
        if (line_changes) {
            __atomic_add_fetch(&can_irq_stat.set_irqs, line_changes,
                               __ATOMIC_RELAXED);
            __atomic_add_fetch(&can_irq_stat.wall_ns, call_ns,
                               __ATOMIC_RELAXED);
            __atomic_add_fetch(&can_irq_stat.thread_ns,
                               thread_end - thread_start, __ATOMIC_RELAXED);
            if (call_ns > can_irq_stat.max_call_ns) {
                __atomic_store_n(&can_irq_stat.max_call_ns, call_ns,
                                 __ATOMIC_RELAXED);
            }
        }
    }
}

static bool can_running(TC4xCanNode *n)
{
    TC4xCanState *s = n->module;

    if (s->tc39x_layout) {
        /* TC3xx MCMCAN has no TC4x per-node clock-enable field (REG 0x70)
         * and no second (high-bit-rate) clock input: the node runs as soon
         * as the module is enabled and software left INIT. */
        return !(REG(s, 0) & 2) && !(CCCR(n) & (INIT | 8)) &&
               clock_get_hz(s->fmcan) && !s->reset_op;
    }
    return !(REG(s, 0) & 2) && !(CCCR(n) & (INIT | 8)) &&
           ((REG(s, 0x70) >> (2 * n->index)) & 3) == 3 &&
           clock_get_hz(s->fmcan) && clock_get_hz(s->fmcanh) &&
           !s->reset_op;
}

static uint64_t can_counter_period(TC4xCanNode *n)
{
    uint32_t timing = CR(n, 0x1c);
    uint64_t ticks = (1 + ((timing >> 16) & 511)) *
                     (3 + ((timing >> 8) & 255) + (timing & 127)) *
                     (1 + ((CR(n, 0x20) >> 16) & 15));
    uint64_t period = clock_get(n->module->fmcan) >> 16;

    /* Fractional periods use 2^-16 ns units, as in the eGTM model. */
    return can_running(n) && period <= UINT64_MAX / ticks ? period * ticks : 0;
}

static bool can_timeout_active(TC4xCanNode *n)
{
    unsigned source = (CR(n, 0x28) >> 1) & 3;

    return (CR(n, 0x28) & 1) && (!source ||
            (source == 1 ? n->event_count : n->rx_count[source - 2]));
}

static bool can_sync_clock_running(TC4xCanNode *n)
{
    TC4xCanState *s = n->module;

    /* The wrapper timer uses fSYNi, independent of M_CAN INIT and fASYNi. */
    return !(REG(s, 0) & 2) &&
           ((REG(s, 0x70) >> (2 * n->index)) & 2) &&
           clock_get_hz(s->fmcanh) && !s->reset_op;
}

static bool can_external_running(TC4xCanNode *n)
{
    return can_sync_clock_running(n) &&
           (NR(n, 0x38) & 0xc000) == 0x8000;
}

static uint64_t can_node_timer_period(TC4xCanNode *n)
{
    unsigned prescale = 1 + ((NR(n, 0x38) >> 8) & 15);
    uint64_t period = clock_get(n->module->fmcanh) >> 16;

    return can_sync_clock_running(n) && !(NR(n, 0x38) & 0x1c0000) &&
           period <= UINT64_MAX / prescale ? period * prescale : 0;
}

static uint64_t can_external_period(TC4xCanNode *n)
{
    return can_external_running(n) ? can_node_timer_period(n) : 0;
}

static void can_tx_request(TC4xCanNode *n, uint32_t requests)
{
    unsigned dedicated = MIN((CR(n, 0xc0) >> 16) & 63, 32);
    unsigned fifo = MIN((CR(n, 0xc0) >> 24) & 63, 32 - dedicated);
    unsigned count = dedicated + fifo;

    if ((CCCR(n) & CCE) || !count) {
        return;
    }
    requests &= UINT32_MAX >> (32 - count);
    requests &= ~TXBRP(n);
    TXBRP(n) |= requests;
    CR(n, 0xd4) &= ~requests;
    CR(n, 0xd8) &= ~requests;
    CR(n, 0xdc) &= ~requests;
    for (unsigned i = 0; i < fifo; i++) {
        if (requests & (1U << n->tx_put)) {
            n->tx_put = dedicated + (n->tx_put - dedicated + 1) % fifo;
        }
    }
}

static bool can_tx_trigger_active(TC4xCanNode *n, unsigned i)
{
    uint32_t config = NR(n, 0x3c + 4 * i);
    return (config & (1U << 24)) && (config & 0xffff);
}

static void can_tx_trigger_advance(TC4xCanNode *n, unsigned i, uint64_t ticks)
{
    unsigned reload = NR(n, 0x3c + 4 * i) & 0xffff;

    /* Request on underflow, one prescaled tick after the count reaches zero. */
    if (ticks > n->tx_trigger_count[i]) {
        ticks -= n->tx_trigger_count[i] + 1;
        n->tx_trigger_count[i] = reload - ticks % (reload + 1);
        can_tx_request(n, 1U << (i + 1));
    } else {
        n->tx_trigger_count[i] -= ticks;
    }
}

static void can_rx_timeout_advance(TC4xCanNode *n, uint64_t ticks)
{
    unsigned previous = n->rx_timeout_count;
    unsigned half = (NR(n, 0x48) & 0xffff) / 2;

    n->rx_timeout_count -= MIN(ticks, previous);
    if (previous > half && n->rx_timeout_count <= half) {
        IR(n) &= ~RX_EVENTS;
        n->rx_timeout_pending = 0;
    }
    if (previous && !n->rx_timeout_count) {
        NR(n, 0x48) |= RX_TE;
        n->rx_timeout_fraction = 0;
    }
}

static void can_external_advance(TC4xCanNode *n, uint64_t ticks)
{
    if ((CR(n, 0x20) & 3) == 2 && can_running(n) &&
        ticks >= 0x10000 - n->external_timestamp) {
        IR(n) |= 1U << 16;
    }
    n->external_timestamp += ticks;
    if ((CR(n, 0x20) & 3) == 2) {
        CR(n, 0x24) = n->external_timestamp;
    }
}

static void can_counter_sync(TC4xCanNode *n)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t elapsed = MAX(now - n->counter_epoch, 0);
    uint64_t period;
    uint64_t lo = elapsed << 16, hi = elapsed >> 48, ticks;

    n->counter_epoch = now;
    period = can_node_timer_period(n);
    if (period && n->rx_timeout_count) {
        uint64_t rx_lo = lo + n->rx_timeout_fraction;
        uint64_t rx_hi = hi + (rx_lo < n->rx_timeout_fraction);
        n->rx_timeout_fraction = divu128(&rx_lo, &rx_hi, period);
        can_rx_timeout_advance(n, rx_lo);
    }
    for (unsigned i = 0; period && i < 3; i++) {
        if (can_tx_trigger_active(n, i)) {
            uint64_t timer_lo = lo + n->tx_trigger_fraction[i];
            uint64_t timer_hi = hi + (timer_lo < n->tx_trigger_fraction[i]);
            n->tx_trigger_fraction[i] = divu128(&timer_lo, &timer_hi, period);
            can_tx_trigger_advance(n, i, timer_lo);
        }
    }
    if ((CR(n, 0x164) & 3) == 1 && can_sync_clock_running(n)) {
        unsigned divisor = 1 + ((CR(n, 0x164) >> 8) & 255);
        uint64_t base = clock_get(n->module->fmcanh) >> 16;
        if (base && base <= UINT64_MAX / divisor) {
            uint64_t tsu_lo = lo + n->tsu_fraction;
            uint64_t tsu_hi = hi + (tsu_lo < n->tsu_fraction);
            n->tsu_fraction = divu128(&tsu_lo, &tsu_hi, base * divisor);
            CR(n, 0x1b0) += tsu_lo;
        }
    }
    period = can_external_period(n);
    if (period) {
        uint64_t ext_lo = lo + n->external_fraction;
        uint64_t ext_hi = hi + (ext_lo < n->external_fraction);
        n->external_fraction = divu128(&ext_lo, &ext_hi, period);
        can_external_advance(n, ext_lo);
    }
    if ((CR(n, 0x20) & 3) == 2) {
        CR(n, 0x24) = n->external_timestamp;
    } else if ((CR(n, 0x20) & 3) != 1) {
        CR(n, 0x24) = 0;
    }
    if ((CR(n, 0x20) & 3) != 1 && !(CR(n, 0x28) & 1)) {
        return;
    }
    period = can_counter_period(n);
    if (!period) {
        return;
    }
    lo += n->counter_fraction;
    hi += lo < n->counter_fraction;
    n->counter_fraction = divu128(&lo, &hi, period);
    ticks = lo;
    if ((CR(n, 0x20) & 3) == 1) {
        if (ticks >= 0x10000 - CR(n, 0x24)) {
            IR(n) |= 1U << 16;
        }
        CR(n, 0x24) = (CR(n, 0x24) + ticks) & 0xffff;
    }
    if (can_timeout_active(n) && CR(n, 0x2c)) {
        if (ticks < CR(n, 0x2c)) {
            CR(n, 0x2c) -= ticks;
        } else {
            ticks -= CR(n, 0x2c);
            CR(n, 0x2c) = 0;
            IR(n) |= 1U << 18;
            /* UM 21.5.3.3: continuous mode immediately reloads TOP. */
            if (!(CR(n, 0x28) & 6) && (CR(n, 0x28) >> 16)) {
                unsigned top = CR(n, 0x28) >> 16;
                CR(n, 0x2c) = top - ticks % top;
            }
        }
    }
}

static uint32_t can_tsu_time(TC4xCanNode *n)
{
    if (n->index && (CR(n, 0x164) & 2)) {
        n = &n->module->node[0];
    }
    can_counter_sync(n);
    return CR(n, 0x1b0);
}

static unsigned can_tsu_capture(TC4xCanNode *n, uint32_t sof)
{
    unsigned index = CR(n, 0x16c) & 15;
    unsigned bit = 1U << index;

    if (!(CR(n, 0x164) & 1)) {
        return 0;
    }
    CR(n, 0x170 + index * 4) = CR(n, 0x164) & 4 ? sof : can_tsu_time(n);
    if (CR(n, 0x168) & bit) {
        CR(n, 0x168) |= bit << 16;
    }
    CR(n, 0x168) |= bit;
    CR(n, 0x16c) = 0xe000 | ((index + 1) & 15);
    return 0x10 | index;
}

static uint64_t can_counter_delay(uint64_t period, unsigned ticks,
                                  uint64_t fraction)
{
    uint64_t lo, hi, delay;

    if (!period || ticks == UINT_MAX) {
        return INT64_MAX;
    }
    mulu64(&lo, &hi, period, ticks);
    hi -= lo < fraction;
    lo -= fraction;
    if (hi >> 15) {
        return INT64_MAX;
    }
    delay = (hi << 48) | (lo >> 16);
    return MAX(delay + !!(lo & 0xffff), 1);
}

static void can_counter_schedule(TC4xCanNode *n)
{
    unsigned ticks = UINT_MAX;
    uint64_t delay;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if ((CR(n, 0x20) & 3) == 1 && !(IR(n) & (1U << 16))) {
        ticks = 0x10000 - CR(n, 0x24);
    }
    if (can_timeout_active(n) && CR(n, 0x2c) &&
        !(IR(n) & (1U << 18))) {
        ticks = MIN(ticks, CR(n, 0x2c));
    }
    delay = can_counter_delay(can_counter_period(n), ticks,
                              n->counter_fraction);
    if (n->rx_timeout_count) {
        unsigned half = (NR(n, 0x48) & 0xffff) / 2;
        unsigned remaining = n->rx_timeout_count;
        if (remaining > half) {
            remaining -= half;
        }
        delay = MIN(delay, can_counter_delay(can_node_timer_period(n),
                    remaining, n->rx_timeout_fraction));
    }
    for (unsigned i = 0; i < 3; i++) {
        if (can_tx_trigger_active(n, i)) {
            delay = MIN(delay, can_counter_delay(can_node_timer_period(n),
                n->tx_trigger_count[i] + 1, n->tx_trigger_fraction[i]));
        }
    }
    if ((CR(n, 0x20) & 3) == 2 && can_running(n) &&
        !(IR(n) & (1U << 16))) {
        delay = MIN(delay, can_counter_delay(can_external_period(n),
                    0x10000 - n->external_timestamp, n->external_fraction));
    }
    if (delay < INT64_MAX - now) {
        timer_mod(n->counter_timer, now + delay);
    } else {
        timer_del(n->counter_timer);
    }
}

static void can_counter_tick(void *opaque)
{
    TC4xCanNode *n = opaque;

    can_counter_sync(n);
    can_fifo_status(n);
    can_kick(n);
    can_irqs(n->module);
    can_counter_schedule(n);
}

/* Per node: STM, GTM and eGTM rising-edge inputs, in that order. */
static void can_timer_trigger(void *opaque, int index, int level)
{
    TC4xCanState *s = opaque;
    TC4xCanNode *n = &s->node[index / 3];
    unsigned source = index % 3;
    bool rising = level && !n->trigger_level[source];

    n->trigger_level[source] = !!level;
    can_counter_sync(n);
    if (rising && can_sync_clock_running(n) &&
        ((NR(n, 0x38) >> 18) & 7) == source + 1) {
        unsigned divisor = 1 + ((NR(n, 0x38) >> 8) & 15);
        if (n->rx_timeout_count && ++n->rx_timeout_fraction == divisor) {
            n->rx_timeout_fraction = 0;
            can_rx_timeout_advance(n, 1);
        }
        if (can_external_running(n) && ++n->external_fraction == divisor) {
            n->external_fraction = 0;
            can_external_advance(n, 1);
        }
        for (unsigned i = 0; i < 3; i++) {
            if (can_tx_trigger_active(n, i) &&
                ++n->tx_trigger_fraction[i] == divisor) {
                n->tx_trigger_fraction[i] = 0;
                can_tx_trigger_advance(n, i, 1);
            }
        }
    }
    can_fifo_status(n);
    can_kick(n);
    can_counter_schedule(n);
    can_irqs(s);
}

static uint8_t *can_ram(TC4xCanNode *n, uint32_t off, unsigned len)
{
    TC4xCanState *s = n->module;
    if (off > s->ram_size || len > s->ram_size - off) {
        IR(n) |= MRAF;
        can_irqs(s);
        return NULL;
    }
    return (uint8_t *)memory_region_get_ram_ptr(&s->ram) + off;
}

static void can_dirty(TC4xCanNode *n, uint32_t off, unsigned len)
{
    memory_region_set_dirty(&n->module->ram, off, len);
}

static unsigned rx_size(TC4xCanNode *n, unsigned fifo)
{
    return MIN((CR(n, 0xa0 + 0x10 * fifo) >> 16) & 127, 64);
}

static void can_fifo_status(TC4xCanNode *n)
{
    unsigned timeout = (CR(n, 0x28) >> 1) & 3;

    if (timeout && !(timeout == 1 ? n->event_count : n->rx_count[timeout - 2])) {
        CR(n, 0x2c) = CR(n, 0x28) >> 16;
    }
    for (unsigned f = 0; f < 2; f++) {
        unsigned size = rx_size(n, f);
        CR(n, 0xa4 + 0x10 * f) =
            (CR(n, 0xa4 + 0x10 * f) & (1U << 25)) |
            n->rx_count[f] | (n->rx_get[f] << 8) | (n->rx_put[f] << 16) |
            ((size && n->rx_count[f] == size) ? 1U << 24 : 0);
    }
    unsigned events = MIN((CR(n, 0xf0) >> 16) & 63, 32);
    CR(n, 0xf4) = (CR(n, 0xf4) & (1U << 25)) |
        n->event_count | (n->event_get << 8) | (n->event_put << 16) |
        ((events && n->event_count == events) ? 1U << 24 : 0);
    unsigned dedicated = MIN((CR(n, 0xc0) >> 16) & 63, 32);
    unsigned fifo = MIN((CR(n, 0xc0) >> 24) & 63, 32 - dedicated);
    unsigned used = dedicated == 32 ? 0 : ctpop32(TXBRP(n) >> dedicated);
    unsigned free = fifo - MIN(used, fifo);
    if (fifo && (CR(n, 0xc0) & (1U << 30))) {
        for (unsigned i = dedicated; i < dedicated + fifo; i++) {
            if (!(TXBRP(n) & (1U << i))) {
                n->tx_put = i;
                break;
            }
        }
    }
    CR(n, 0xc4) = fifo ? free | (n->tx_get << 8) |
        (n->tx_put << 16) | (!free ? 1U << 21 : 0) : 0;
}

/* Return action (FIFO0/1, reject, priority, buffer), plus filter metadata. */
static unsigned can_filter(TC4xCanNode *n, const qemu_can_frame *frame,
                           unsigned *index, unsigned *buffer, bool *sync)
{
    bool extended = frame->can_id & QEMU_CAN_EFF_FLAG;
    bool remote = frame->can_id & QEMU_CAN_RTR_FLAG;
    uint32_t id = frame->can_id & (extended ? QEMU_CAN_EFF_MASK :
                                            QEMU_CAN_SFF_MASK);
    uint32_t cfg = CR(n, extended ? 0x88 : 0x84);
    unsigned count = MIN((cfg >> 16) & (extended ? 127 : 255),
                         extended ? 64 : 128);
    if (remote && (CR(n, 0x80) & (extended ? 1 : 2))) {
        return 3;
    }
    for (unsigned i = 0; i < count; i++) {
        unsigned stride = extended ? 8 : 4;
        uint8_t *p = can_ram(n, (cfg & 0xfffc) + i * stride, stride);
        if (!p) {
            return 3;
        }
        uint32_t w0 = ldl_le_p(p), w1 = extended ? ldl_le_p(p + 4) : w0;
        unsigned action = extended ? w0 >> 29 : (w0 >> 27) & 7;
        unsigned type = w1 >> 30;
        uint32_t id1 = extended ? w0 & 0x1fffffff : (w0 >> 16) & 0x7ff;
        uint32_t id2 = w1 & (extended ? 0x1fffffff : 0x7ff);
        uint32_t match_id = extended && type != 3 ? id & CR(n, 0x90) : id;
        bool match;
        if (!action) {
            continue;
        }
        if (action == 7) {
            match = id == id1;
        } else if (type == 0 || (extended && type == 3)) {
            match = match_id >= id1 && match_id <= id2;
        } else if (type == 1) {
            match = match_id == id1 || match_id == id2;
        } else if (type == 2) {
            match = (match_id & id2) == (id1 & id2);
        } else {
            match = false;
        }
        if (match) {
            if (action == 7 && (id2 & 0x600)) {
                qemu_log_mask(LOG_UNIMP,
                              "tc4x-can: debug filter unsupported\n");
                return 3;
            }
            *index = i;
            *buffer = id2 & 63;
            /* A locked dedicated buffer does not stop the filter search. */
            if (action == 7 &&
                (CR(n, 0x98 + (*buffer / 32) * 4) & (1U << (*buffer % 32)))) {
                continue;
            }
            *sync = !!(w1 & (extended ? 1U << 29 : 1U << 15));
            return action;
        }
    }
    *index = 0x80;
    return MIN((CR(n, 0x80) >> (extended ? 2 : 4)) & 3, 2) + 1;
}

static bool can_rx(TC4xCanNode *n, const qemu_can_frame *frame,
                   uint16_t timestamp, uint32_t tsu_sof)
{
    unsigned index = 0, buffer = 0;
    bool fd = frame->flags & QEMU_CAN_FRMF_TYPE_FD;
    bool ext = frame->can_id & QEMU_CAN_EFF_FLAG;
    bool remote = frame->can_id & QEMU_CAN_RTR_FLAG;
    bool sync = false;
    unsigned action, capacity, len, fifo = 0, slot;
    uint32_t off, cfg = 0;
    if (!can_running(n) || (frame->can_id & QEMU_CAN_ERR_FLAG) ||
        (fd && (!(CCCR(n) & (1U << 8)) || remote))) {
        return false;
    }
    /* Protocol status describes valid traffic even when no acceptance filter
     * stores the frame (UM 21.7.76). RFDF remains set across classic frames;
     * RESI/RBRS describe the most recent FD frame. */
    CR(n, 0x44) &= ~7U;
    if (fd) {
        CR(n, 0x44) = (CR(n, 0x44) & ~0x1800U) | 0x2000 |
            ((frame->flags & QEMU_CAN_FRMF_ESI) ? 0x800 : 0) |
            ((frame->flags & QEMU_CAN_FRMF_BRS) ? 0x1000 : 0);
        if (frame->flags & QEMU_CAN_FRMF_BRS) {
            CR(n, 0x44) &= ~0x700U;
        }
    }
    action = can_filter(n, frame, &index, &buffer, &sync);
    if (action == 3 || action > 7) {
        return true; /* Filtering does not prevent the bus acknowledgement. */
    }
    if (CCCR(n) & (1U << 10)) {
        timestamp = sync ? can_tsu_capture(n, tsu_sof) : 0;
    }
    if (action == 4 || action == 5 || action == 6) {
        IR(n) |= 1U << 8;
        CR(n, 0x94) = ((index & 127) << 8) | (ext ? 1U << 15 : 0);
        if (action == 4) {
            can_irqs(n->module);
            return true;
        }
    }
    if (action == 7) {
        capacity = element_size[(CR(n, 0xbc) >> 8) & 7];
        off = (CR(n, 0xac) & 0xfffc) + buffer * (capacity + 8);
        slot = buffer;
    } else {
        fifo = action == 2 || action == 6;
        unsigned size = rx_size(n, fifo);
        cfg = CR(n, 0xa0 + fifo * 16);
        if (!size || n->rx_count[fifo] == size) {
            IR(n) |= 1U << (3 + 4 * fifo);
            CR(n, 0xa4 + fifo * 16) |= 1U << 25;
            if (!size || !(cfg & (1U << 31))) {
                can_irqs(n->module);
                return true;
            }
            n->rx_get[fifo] = (n->rx_get[fifo] + 1) % size;
            n->rx_count[fifo]--;
        }
        capacity = element_size[(CR(n, 0xbc) >> (4 * fifo)) & 7];
        slot = n->rx_put[fifo];
        off = (cfg & 0xfffc) + slot * (capacity + 8);
    }
    uint8_t *p = can_ram(n, off, capacity + 8);
    if (!p) {
        return true;
    }
    uint32_t id = ext ? (frame->can_id & QEMU_CAN_EFF_MASK) | (1U << 30) :
                       (frame->can_id & QEMU_CAN_SFF_MASK) << 18;
    id |= (remote ? 1U << 29 : 0) |
          ((frame->flags & QEMU_CAN_FRMF_ESI) ? 1U << 31 : 0);
    uint32_t dlc = fd ? can_len2dlc(frame->can_dlc) : frame->can_dlc & 15;
    uint32_t info = dlc << 16 |
        ((frame->flags & QEMU_CAN_FRMF_BRS) ? 1U << 20 : 0) |
        (fd ? 1U << 21 : 0) | (index << 24) | timestamp;
    stl_le_p(p, id);
    stl_le_p(p + 4, info);
    len = remote ? 0 : MIN(frame->can_dlc, fd ? 64 : 8);
    memcpy(p + 8, frame->data, MIN(capacity, len));
    can_dirty(n, off, capacity + 8);
    if (action == 7) {
        CR(n, 0x98 + (buffer / 32) * 4) |= 1U << (buffer % 32);
        IR(n) |= 1U << 19;
    } else {
        n->rx_count[fifo]++;
        n->rx_put[fifo] = (slot + 1) % rx_size(n, fifo);
        IR(n) |= 1U << (fifo * 4);
        if (n->rx_count[fifo] == rx_size(n, fifo)) {
            IR(n) |= 1U << (2 + fifo * 4);
        }
        unsigned watermark = (cfg >> 24) & 127;
        if (watermark && n->rx_count[fifo] == watermark) {
            IR(n) |= 1U << (1 + fifo * 4);
        }
        if (action == 5 || action == 6) {
            CR(n, 0x94) |= slot | ((fifo + 2) << 6);
        }
    }
    can_fifo_status(n);
    can_counter_schedule(n);
    can_irqs(n->module);
    return true;
}

static bool can_can_receive(CanBusClientState *client)
{
    TC4xCanNode *n = container_of(client, TC4xCanNode, client);

    /* PORTCTRL.LBM selects the private module bus. The M_CAN test loopback
     * modes also disconnect the actual RX input (UM 21.5.3.1.10). */
    return can_running(n) && !(NR(n, 0x4c) & 0x100) &&
           !((CCCR(n) & 0x80) && (CR(n, 0x10) & 0x10));
}

static bool can_internal_can_receive(CanBusClientState *client)
{
    TC4xCanNode *n = container_of(client, TC4xCanNode, internal_client);

    return can_running(n) && (NR(n, 0x4c) & 0x100) &&
           !((CCCR(n) & 0x80) && (CR(n, 0x10) & 0x10));
}

static ssize_t can_receive_frames(TC4xCanNode *n,
                                  const qemu_can_frame *frames, size_t count)
{
    size_t accepted = 0;

    can_counter_sync(n);
    for (size_t i = 0; i < count; i++) {
        /* CAN bus transport carries whole frames, without an SOF timestamp. */
        if (can_rx(n, &frames[i], CR(n, 0x24), can_tsu_time(n))) {
            accepted++;
            can_diag_frame(n);
        }
    }
    can_counter_schedule(n);
    can_irqs(n->module);
    /* Bus monitoring receives but must not acknowledge another transmitter. */
    return CCCR(n) & (1U << 5) ? 0 : accepted;
}

static ssize_t can_receive(CanBusClientState *client,
                           const qemu_can_frame *frames, size_t count)
{
    TC4xCanNode *n = container_of(client, TC4xCanNode, client);

    return can_can_receive(client) ? can_receive_frames(n, frames, count) : 0;
}

static ssize_t can_internal_receive(CanBusClientState *client,
                                    const qemu_can_frame *frames, size_t count)
{
    TC4xCanNode *n = container_of(client, TC4xCanNode, internal_client);

    return can_internal_can_receive(client) ?
           can_receive_frames(n, frames, count) : 0;
}

static CanBusClientInfo can_client_info = {
    .can_receive = can_can_receive, .receive = can_receive,
};

static CanBusClientInfo can_internal_client_info = {
    .can_receive = can_internal_can_receive, .receive = can_internal_receive,
};

static bool can_port_connected(TC4xCanNode *n)
{
    TC4xCanState *s = n->module;

    /* UM 21.4.3.3.1, Fig. 370 / Table 972: LBM=0, LOUT=1 connects
     * the internal bus to this port's external pins. The connection is
     * independent of the M_CAN core's INIT and TEST loopback state. */
    return (NR(n, 0x4c) & 0x300) == 0x200 && !(REG(s, 0) & 2) &&
           !s->reset_op && clock_get(s->fmcan) && clock_get(s->fmcanh);
}

static bool can_bridge_external_ready(CanBusClientState *client)
{
    return can_port_connected(container_of(client, TC4xCanNode, bridge_external));
}

static bool can_bridge_internal_ready(CanBusClientState *client)
{
    return can_port_connected(container_of(client, TC4xCanNode, bridge_internal));
}

static ssize_t can_bridge_external_receive(CanBusClientState *client,
                                           const qemu_can_frame *frames,
                                           size_t count)
{
    TC4xCanNode *n = container_of(client, TC4xCanNode, bridge_external);

    return can_port_connected(n) ?
           can_bus_client_send(&n->bridge_internal, frames, count) : 0;
}

static ssize_t can_bridge_internal_receive(CanBusClientState *client,
                                           const qemu_can_frame *frames,
                                           size_t count)
{
    TC4xCanNode *n = container_of(client, TC4xCanNode, bridge_internal);

    return can_port_connected(n) ?
           can_bus_client_send(&n->bridge_external, frames, count) : 0;
}

static CanBusClientInfo can_bridge_external_info = {
    .can_receive = can_bridge_external_ready,
    .receive = can_bridge_external_receive,
};

static CanBusClientInfo can_bridge_internal_info = {
    .can_receive = can_bridge_internal_ready,
    .receive = can_bridge_internal_receive,
};

static void can_event(TC4xCanNode *n, uint32_t id, uint32_t info,
                      bool cancelled)
{
    unsigned size = MIN((CR(n, 0xf0) >> 16) & 63, 32);
    uint32_t event = (info & 0xff3f0000) | ((cancelled ? 2U : 1U) << 22);

    if (CCCR(n) & ((1U << 10) | (1U << 11))) {
        event |= info & 0xff00; /* Wide message marker, implicit with UTSU. */
        if ((CCCR(n) & (1U << 10)) && (info & (1U << 22))) {
            event |= can_tsu_capture(n, n->tx_tsu_timestamp);
        }
    } else {
        event |= n->tx_timestamp;
    }
    if (!size || n->event_count == size) {
        IR(n) |= 1U << 15;
        CR(n, 0xf4) |= 1U << 25;
        return;
    }
    uint32_t off = (CR(n, 0xf0) & 0xfffc) + n->event_put * 8;
    uint8_t *p = can_ram(n, off, 8);
    if (!p) {
        return;
    }
    stl_le_p(p, id);
    stl_le_p(p + 4, event);
    can_dirty(n, off, 8);
    n->event_put = (n->event_put + 1) % size;
    n->event_count++;
    IR(n) |= 1U << 12;
    if (n->event_count == size) {
        IR(n) |= 1U << 14;
    }
    if (n->event_count == ((CR(n, 0xf0) >> 24) & 63)) {
        IR(n) |= 1U << 13;
    }
}

/* Retain remaining fCAN cycles across a clock gate/update. Rounding is
 * conservative (at most one fCAN cycle per pause), never early completion.
 */
static void can_tx_pause(TC4xCanNode *n)
{
    if (timer_pending(n->timer)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        uint64_t elapsed = clock_ns_to_ticks(n->module->fmcan,
                                            MAX(now - n->tx_epoch, 0));
        n->tx_ticks_left -= MIN(n->tx_ticks_left, elapsed);
        timer_del(n->timer);
    }
}

static void can_tx_schedule(TC4xCanNode *n)
{
    uint64_t ns = clock_ticks_to_ns(n->module->fmcan, n->tx_ticks_left);

    /* ceil to nanoseconds, including a fractional final clock cycle. */
    if (clock_ns_to_ticks(n->module->fmcan, ns) < n->tx_ticks_left) {
        ns++;
    }
    n->tx_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod_ns(n->timer, n->tx_epoch + ns);
}

static void can_kick(TC4xCanNode *n)
{
    bool loop = (CCCR(n) & 0x80) && (CR(n, 0x10) & 0x10);

    if (n->tx_stage == 1 && !TXBRP(n)) {
        timer_del(n->timer);
        n->tx_stage = 0;
    }
    if ((CCCR(n) & 0x10) && !TXBRP(n) && !n->tx_stage &&
        (CCCR(n) & 9) != 9) {
        can_counter_sync(n);
        CCCR(n) |= 9;
        can_counter_schedule(n);
    }
    if (!can_running(n) || (CCCR(n) & 4) ||
        ((CCCR(n) & 0x20) && !loop)) {
        can_tx_pause(n);
        /* INIT aborts the serial operation; pending requests may restart
         * when software leaves INIT. Clock gating only pauses the frame. */
        if (CCCR(n) & INIT) {
            if (n->tx_stage == 2 && n->tx_cancelled) {
                /* INIT aborts transmission: a requested cancellation must
                 * finish, rather than resurrecting the frame on restart. */
                uint32_t bit = 1U << n->tx_slot;
                TXBRP(n) &= ~bit;
                CR(n, 0xdc) |= bit;
                if (CR(n, 0xe4) & bit) {
                    IR(n) |= 1U << 10;
                }
                can_fifo_status(n);
            }
            n->tx_stage = 0;
            n->tx_cancelled = false;
            n->tx_ticks_left = 0;
        }
        return;
    }
    if (!n->tx_stage && TXBRP(n)) {
        /* Selection happens in the next device event. Requests in the same
         * MMIO transaction batch arbitrate together, before SOF. */
        n->tx_stage = 1;
        n->tx_ticks_left = 0;
    }
    if (n->tx_stage && !timer_pending(n->timer)) {
        can_tx_schedule(n);
    }
}

static void can_tx_start(TC4xCanNode *n)
{
    unsigned dedicated = MIN((CR(n, 0xc0) >> 16) & 63, 32);
    unsigned fifo = MIN((CR(n, 0xc0) >> 24) & 63, 32 - dedicated);
    uint32_t candidates = TXBRP(n);
    if (fifo && !(CR(n, 0xc0) & (1U << 30))) {
        /* Only the FIFO head competes with dedicated buffers. */
        for (unsigned i = 0; i < fifo; i++) {
            if (TXBRP(n) & (1U << n->tx_get)) {
                break;
            }
            n->tx_get = dedicated + (n->tx_get - dedicated + 1) % fifo;
        }
        uint32_t mask = dedicated ? UINT32_MAX >> (32 - dedicated) : 0;
        candidates &= mask | (1U << n->tx_get);
    }
    unsigned slot = ctz32(candidates);
    unsigned capacity = element_size[CR(n, 0xc8) & 7];
    uint64_t best = UINT64_MAX;
    for (uint32_t todo = candidates; todo; todo &= todo - 1) {
        unsigned candidate = ctz32(todo);
        uint32_t addr = (CR(n, 0xc0) & 0xfffc) + candidate * (capacity + 8);
        uint8_t *element = can_ram(n, addr, 8);
        if (!element) {
            CCCR(n) |= INIT;
            can_kick(n);
            can_irqs(n->module);
            return;
        }
        uint32_t id = ldl_le_p(element);
        bool ext = id & (1U << 30);
        uint64_t key = ((uint64_t)(id & 0x1fffffff) << 2) |
                       (ext ? 2 : 0) | ((id >> 29) & 1);
        if (key < best) {
            best = key;
            slot = candidate;
        }
    }
    uint32_t off = (CR(n, 0xc0) & 0xfffc) + slot * (capacity + 8);
    uint8_t *p = can_ram(n, off, capacity + 8);
    if (!p) {
        CCCR(n) |= INIT;
        can_kick(n);
        can_irqs(n->module);
        return;
    }
    uint32_t id = ldl_le_p(p), info = ldl_le_p(p + 4);
    bool fd = (info & (1U << 21)) && (CCCR(n) & (1U << 8)) &&
              !(id & (1U << 29));
    qemu_can_frame frame = { 0 };
    frame.can_id = (id & (1U << 30)) ?
        (id & QEMU_CAN_EFF_MASK) | QEMU_CAN_EFF_FLAG : (id >> 18) & 0x7ff;
    if (id & (1U << 29)) {
        frame.can_id |= QEMU_CAN_RTR_FLAG;
    }
    frame.can_dlc = (info >> 16) & 15;
    if (fd) {
        frame.can_dlc = can_dlc2len(frame.can_dlc);
        frame.flags = QEMU_CAN_FRMF_TYPE_FD |
            ((info & (1U << 20)) && (CCCR(n) & (1U << 9)) ?
             QEMU_CAN_FRMF_BRS : 0);
        /* UM 21.7.119.1: software ESI is ORed with the passive state. */
        if ((id & (1U << 31)) || (CR(n, 0x40) & 255) >= 128 ||
            (CR(n, 0x40) & (1U << 15))) {
            frame.flags |= QEMU_CAN_FRMF_ESI;
        }
    }
    id = (id & ~(1U << 31)) |
         ((frame.flags & QEMU_CAN_FRMF_ESI) ? 1U << 31 : 0);
    info = (info & ~(3U << 20)) | (fd ? 1U << 21 : 0) |
           ((frame.flags & QEMU_CAN_FRMF_BRS) ? 1U << 20 : 0);
    unsigned len = MIN(frame.can_dlc, fd ? 64 : 8);
    memcpy(frame.data, p + 8, MIN(capacity, len));
    n->tx_slot = slot;
    n->tx_id = id;
    n->tx_info = info;
    memcpy(n->tx_data, frame.data, sizeof(n->tx_data));
    n->tx_cancelled = false;
    n->tx_stage = 2;
    n->tx_timestamp = CR(n, 0x24);
    n->tx_tsu_timestamp = can_tsu_time(n);
    n->tx_ticks_left = tc4x_can_wire_ticks(
        tc4x_can_wire_bits(id, info, frame.data, CCCR(n) & (1U << 15)),
        CR(n, 0x1c), CR(n, 0x0c));
    can_tx_schedule(n);
}

static void can_tx(void *opaque)
{
    TC4xCanNode *n = opaque;
    can_counter_sync(n);
    if (!can_running(n)) {
        return;
    }
    n->tx_ticks_left = 0;
    if (n->tx_stage == 3) {
        n->tx_stage = 0;
        can_kick(n);
        return;
    }
    if (n->tx_stage == 1) {
        if (TXBRP(n)) {
            can_tx_start(n);
        } else {
            n->tx_stage = 0;
        }
        return;
    }
    if (n->tx_stage != 2) {
        return;
    }
    unsigned dedicated = MIN((CR(n, 0xc0) >> 16) & 63, 32);
    unsigned fifo = MIN((CR(n, 0xc0) >> 24) & 63, 32 - dedicated);
    unsigned slot = n->tx_slot;
    uint32_t id = n->tx_id, info = n->tx_info;
    bool fd = info & (1U << 21);
    bool loop = (CCCR(n) & (1U << 7)) && (CR(n, 0x10) & (1U << 4));
    qemu_can_frame frame = { 0 };
    frame.can_id = (id & (1U << 30)) ?
        (id & QEMU_CAN_EFF_MASK) | QEMU_CAN_EFF_FLAG : (id >> 18) & 0x7ff;
    if (id & (1U << 29)) {
        frame.can_id |= QEMU_CAN_RTR_FLAG;
    }
    frame.can_dlc = (info >> 16) & 15;
    if (fd) {
        frame.can_dlc = can_dlc2len(frame.can_dlc);
        frame.flags = QEMU_CAN_FRMF_TYPE_FD |
            ((info & (1U << 20)) ? QEMU_CAN_FRMF_BRS : 0) |
            ((id & (1U << 31)) ? QEMU_CAN_FRMF_ESI : 0);
    }
    memcpy(frame.data, n->tx_data, sizeof(frame.data));
    bool ack = loop;
    if (loop) {
        can_rx(n, &frame, n->tx_timestamp, n->tx_tsu_timestamp);
    }
    if (!(loop && (CCCR(n) & (1U << 5)))) {
        if (NR(n, 0x4c) & 0x100) {
            ack |= can_bus_client_send(&n->internal_client, &frame, 1) > 0;
        } else if (n->client.bus) {
            ack |= can_bus_client_send(&n->client, &frame, 1) > 0;
        }
    }
    if (ack) {
        can_diag_frame(n);
    }
    if (!ack) {
        CR(n, 0x44) = (CR(n, 0x44) & ~7U) | 3; /* ACK error. */
        unsigned old_tec = CR(n, 0x40) & 255;
        unsigned tec = MIN(old_tec + 8, 128);

        /* CEL logs protocol errors which increment TEC/REC. The existing
         * passive ACK exception caps TEC at 128; those later ACK errors do
         * not increment either counter. ELO is set after CEL saturates. */
        if (tec != old_tec) {
            if (((CR(n, 0x40) >> 16) & 255) != 255) {
                CR(n, 0x40) += 1U << 16;
            } else {
                IR(n) |= 1U << 22;
            }
        }
        CR(n, 0x40) = (CR(n, 0x40) & ~255U) | tec;
        IR(n) |= 1U << 27;
        if ((CCCR(n) & (1U << 6)) || n->tx_cancelled) {
            TXBRP(n) &= ~(1U << slot);
            CR(n, 0xdc) |= 1U << slot;
            if (CR(n, 0xe4) & (1U << slot)) {
                IR(n) |= 1U << 10;
            }
        }
    } else {
        TXBRP(n) &= ~(1U << slot);
        CR(n, 0xd8) |= 1U << slot;
        if (n->tx_cancelled) {
            CR(n, 0xdc) |= 1U << slot;
            if (CR(n, 0xe4) & (1U << slot)) {
                IR(n) |= 1U << 10;
            }
        }
        CR(n, 0x44) &= ~7U;
        if (fd && (frame.flags & QEMU_CAN_FRMF_BRS)) {
            CR(n, 0x44) &= ~0x700U;
        }
        if (CR(n, 0x40) & 255) {
            CR(n, 0x40)--;
        }
        if (CR(n, 0xe0) & (1U << slot)) {
            IR(n) |= 1U << 9;
        }
        if (info & (1U << 23)) {
            can_event(n, id, info, n->tx_cancelled);
        }
    }
    if (fifo && slot >= dedicated && !(TXBRP(n) & (1U << slot))) {
        n->tx_get = dedicated + (slot - dedicated + 1) % fifo;
        if (!(TXBRP(n) >> dedicated)) {
            IR(n) |= 1U << 11;
        }
    }
    n->tx_stage = 3;
    n->tx_cancelled = false;
    n->tx_ticks_left = tc4x_can_wire_ticks((TC4xCanWireBits){ .nominal = 3 },
                                         CR(n, 0x1c), CR(n, 0x0c));
    can_update_error_levels(n);
    can_fifo_status(n);
    can_counter_schedule(n);
    can_irqs(n->module);
    can_kick(n);
}

static void can_node_reset(TC4xCanNode *n)
{
    n->tx_stage = n->tx_slot = 0;
    n->tx_cancelled = false;
    n->tx_id = n->tx_info = 0;
    memset(n->tx_data, 0, sizeof(n->tx_data));
    n->tx_ticks_left = 0;
    n->tx_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_del(n->timer);
    timer_del(n->counter_timer);
    n->counter_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    n->counter_fraction = 0;
    n->tx_timestamp = 0;
    n->external_fraction = 0;
    n->external_timestamp = 0;
    n->tsu_fraction = 0;
    n->tx_tsu_timestamp = 0;
    memset(n->tx_trigger_count, 0, sizeof(n->tx_trigger_count));
    memset(n->tx_trigger_fraction, 0, sizeof(n->tx_trigger_fraction));
    n->rx_timeout_count = 0;
    n->rx_timeout_fraction = 0;
    n->rx_timeout_pending = 0;
    memset(&NR(n, 0x28), 0, 0x400 - 0x28);
    for (unsigned i = 0; i < 3; i++) {
        NR(n, 0x3c + 4 * i) = (i + 1) << 16;
    }
    CR(n, 0) = n->module->crel;
    CR(n, 4) = 0x87654321;
    CR(n, 0x0c) = 0x0a33;
    CR(n, 0x10) = 0x80;
    CCCR(n) = INIT;
    CR(n, 0x1c) = 0x06000a03;
    CR(n, 0x28) = 0xffff0000;
    CR(n, 0x2c) = 0xffff;
    CR(n, 0x44) = 0x707;
    CR(n, 0x90) = 0x1fffffff;
    CR(n, 0x160) = 0x10081114;
    CR(n, 0x16c) = 0xe000;
    memset(n->rx_get, 0, sizeof(n->rx_get));
    memset(n->rx_put, 0, sizeof(n->rx_put));
    memset(n->rx_count, 0, sizeof(n->rx_count));
    n->event_get = n->event_put = n->event_count = n->tx_put = n->tx_get = 0;
}

static void can_reset_tick(void *opaque)
{
    TC4xCanState *s = opaque;
    for (unsigned i = 0; i < 4; i++) {
        can_counter_sync(&s->node[i]);
    }
    if (s->reset_op == 1) {
        for (unsigned i = 0; i < 4; i++) {
            can_node_reset(&s->node[i]);
        }
        REG(s, 0x70) = 0;
        REG(s, 0xc) &= ~1U;
        REG(s, 0x10) &= ~1U;
        REG(s, 0x14) |= 1 | (s->reset_group_pending << 8);
        s->reset_group_pending = 0;
    } else if (s->reset_op == 2) {
        memset(memory_region_get_ram_ptr(&s->ram), 0, s->ram_size);
        memory_region_set_dirty(&s->ram, 0, s->ram_size);
        REG(s, 0x70) &= ~RBUSY;
    }
    s->reset_op = 0;
    for (unsigned i = 0; i < 4; i++) {
        can_kick(&s->node[i]);
        can_counter_schedule(&s->node[i]);
    }
    can_irqs(s);
}

static void can_schedule_reset(TC4xCanState *s)
{
    if (s->reset_op && !(REG(s, 0) & 2) && clock_get_hz(s->fmcanh)) {
        uint64_t ticks = s->reset_op == 2 ? s->ram_size / 4 : 4;
        timer_mod_ns(s->reset_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                     MAX(1, clock_ticks_to_ns(s->fmcanh, ticks)));
    } else {
        timer_del(s->reset_timer);
    }
}

static void can_request_kernel_reset(TC4xCanState *s)
{
    if (s->reset_op != 1) {
        /* Kernel reset preempts RAM initialization. */
        timer_del(s->reset_timer);
        s->reset_op = 1;
    }
    if (!timer_pending(s->reset_timer)) {
        can_schedule_reset(s);
    }
}

static void can_reset_group(void *opaque, int group, int level)
{
    TC4xCanState *s = opaque;
    uint8_t bit = 1u << group;
    bool rising = level && !(s->reset_group_level & bit);

    s->reset_group_level = (s->reset_group_level & ~bit) | (level ? bit : 0);
    if (rising && (REG(s, 0xc) & (bit << 8))) {
        s->reset_group_pending |= bit;
        can_request_kernel_reset(s);
    }
}

static void can_reconfigure(TC4xCanNode *n)
{
    CR(n, 0x2c) = CR(n, 0x28) >> 16;
    TXBRP(n) = CR(n, 0xd4) = CR(n, 0xd8) = CR(n, 0xdc) = 0;
    timer_del(n->timer);
    n->tx_stage = 0;
    n->tx_cancelled = false;
    n->tx_ticks_left = 0;
    memset(n->rx_get, 0, sizeof(n->rx_get));
    memset(n->rx_put, 0, sizeof(n->rx_put));
    memset(n->rx_count, 0, sizeof(n->rx_count));
    n->event_get = n->event_put = n->event_count = 0;
    n->tx_get = n->tx_put = MIN((CR(n, 0xc0) >> 16) & 63, 32);
    CR(n, 0xa4) = CR(n, 0xb4) = CR(n, 0xf4) = 0;
    can_fifo_status(n);
}

static uint64_t can_read(void *opaque, hwaddr addr, unsigned size)
{
    TC4xCanState *s = opaque;
    uint32_t value;
    if (addr >= 0x100 && addr < 0x1100) {
        TC4xCanNode *n = &s->node[(addr - 0x100) / 0x400];
        unsigned off = (addr - 0x100) % 0x400;
        can_counter_sync(n);
        can_fifo_status(n);
        can_kick(n);
        can_counter_schedule(n);
        can_irqs(s);
        value = (off & ~3) == 0x2b0 ? can_tsu_time(n) : REG(s, addr & ~3);
        if ((off & ~3) == 0x144) {
            /* Functional bus synchronization completes when INIT is released.
             * MCAL waits for ACT != synchronizing before enabling interrupts.
             * Receives are atomic whole frames; Tx has a scheduled interval.
             */
            unsigned activity = can_running(n) ?
                                (timer_pending(n->timer) ? 3 : 1) : 0;
            value = (value & ~0x18U) | (activity << 3);
        }
        if (off >= 0x270 && off < 0x2b0 && (NR(n, 0x4c) & (1U << 10))) {
            CR(n, 0x168) &= ~(0x10001U << ((off - 0x270) / 4));
        }
        if (NR(n, 0x4c) & (1U << 10)) {
            if ((off & ~3) == 0x140) {
                CR(n, 0x40) &= ~0x00ff0000U;
            } else if ((off & ~3) == 0x144) {
                CR(n, 0x44) = (CR(n, 0x44) & ~0x7f07U) | 0x707;
            }
        }
        can_diag_register(n, off, false);
        can_diag_state(n, can_running(n));
    } else {
        value = REG(s, addr & ~3);
    }
    return (value >> ((addr & 3) * 8)) &
           (UINT32_MAX >> (32 - size * 8));
}

static void can_ack_fifo(TC4xCanNode *n, unsigned fifo, unsigned ack)
{
    unsigned size = rx_size(n, fifo);
    if (size && ack < size && n->rx_count[fifo]) {
        unsigned used = (ack + size - n->rx_get[fifo]) % size + 1;
        if (used <= n->rx_count[fifo]) {
            n->rx_get[fifo] = (ack + 1) % size;
            n->rx_count[fifo] -= used;
        }
    }
}

static void can_node_write(TC4xCanNode *n, unsigned off,
                           uint32_t value, uint32_t lanes)
{
    uint32_t old = NR(n, off), merged = (old & ~lanes) | value;
    bool config = (CCCR(n) & 3) == 3;
    if (off >= 0x270 && off < 0x2b0) {
        return; /* Timestamp capture registers are read-only. */
    }
    switch (off) {
    case 0x260: case 0x268: case 0x26c:
        break;
    case 0x264:
        if (config) {
            NR(n, off) = merged & (n->index ? 0xff07 : 0xff05);
            n->tsu_fraction = 0;
            if (!(merged & 1)) {
                CR(n, 0x1b0) = 0;
            }
        }
        break;
    case 0x2b0:
        /* The common TSU IP restarts its counter on any ATB write. */
        NR(n, off) = 0;
        n->tsu_fraction = 0;
        break;
    case 0x28: case 0x100: case 0x104: case 0x140: case 0x144:
    case 0x194: case 0x1a4: case 0x1b4: case 0x1c4: case 0x1cc:
    case 0x1d8: case 0x1dc: case 0x1f4:
        break;
    case 0x118:
        /* Protected fields may only change while INIT and CCE were set. */
        CCCR(n) = config ? merged & 0xffff :
                  (old & ~0x13U) | (merged & 0x11) |
                  ((old & INIT) ? merged & CCE : 0);
        if (!(CCCR(n) & INIT)) {
            CCCR(n) &= ~CCE;
        }
        CCCR(n) = (CCCR(n) & ~8U) | (old & 8); /* CSA is read-only. */
        if (!(CCCR(n) & 0x10)) {
            CCCR(n) &= ~8U;
        } else if (old & 8) {
            /* Software cannot restart a node while stop is acknowledged. */
            CCCR(n) |= INIT;
        }
        if ((CCCR(n) & CCE) && !(old & CCE)) {
            can_reconfigure(n);
        }
        break;
    case 0x38:
        NR(n, off) = merged & 0x1ccf00;
        if ((old ^ merged) & 0x1c0f00) {
            memset(n->tx_trigger_fraction, 0, sizeof(n->tx_trigger_fraction));
            n->rx_timeout_fraction = 0;
        }
        if ((old ^ merged) & 0x1ccf00) {
            n->external_fraction = 0;
        }
        if (merged & 0x4000) {
            NR(n, off) &= ~0x8000U;
            n->external_timestamp = 0;
            n->external_fraction = 0;
        }
        if ((CR(n, 0x20) & 3) == 2) {
            CR(n, 0x24) = n->external_timestamp;
        }
        break;
    case 0x3c: case 0x40: case 0x44: {
        unsigned index = (off - 0x3c) / 4;
        NR(n, off) = (merged & 0x0100ffff) | ((index + 1) << 16);
        if (lanes & 0xffff) {
            n->tx_trigger_count[index] = merged & 0xffff;
            n->tx_trigger_fraction[index] = 0;
        }
        break;
    }
    case 0x4c:
        NR(n, off) = merged & 0x707;
        break;
    case 0x48:
        /* TE is write-zero-to-clear; only writes to RELOAD start the timer. */
        NR(n, off) = (merged & (RX_TEIE | 0xffff)) | (old & merged & RX_TE);
        if (lanes & 0xffff) {
            n->rx_timeout_count = merged & 0xffff;
            n->rx_timeout_fraction = 0;
            n->rx_timeout_pending = IR(n) & CR(n, 0x54) & RX_EVENTS;
        }
        break;
    case 0x150: case 0x198: case 0x19c:
        NR(n, off) &= ~value;
        break;
    case 0x1d0:
        can_tx_request(n, value);
        break;
    case 0x1d4: {
        unsigned dedicated = MIN((CR(n, 0xc0) >> 16) & 63, 32);
        unsigned fifo = MIN((CR(n, 0xc0) >> 24) & 63, 32 - dedicated);
        unsigned count = dedicated + fifo;
        uint32_t cancel = count ? value & (UINT32_MAX >> (32 - count)) : 0;

        CR(n, 0xd4) |= cancel;
        if (n->tx_stage == 2 && (cancel & (1U << n->tx_slot))) {
            n->tx_cancelled = true;
            cancel &= ~(1U << n->tx_slot);
        }
        TXBRP(n) &= ~cancel;
        CR(n, 0xdc) |= cancel;
        if (cancel & CR(n, 0xe4)) {
            IR(n) |= 1U << 10;
        }
        break;
    }
    case 0x1a8: case 0x1b8:
        can_ack_fifo(n, off == 0x1b8, merged & 63);
        NR(n, off) = merged & 63;
        break;
    case 0x1f8: {
        unsigned size = MIN((CR(n, 0xf0) >> 16) & 63, 32);
        unsigned ack = merged & 31;
        if (size && ack < size && n->event_count) {
            unsigned used = (ack + size - n->event_get) % size + 1;
            if (used <= n->event_count) {
                n->event_get = (ack + 1) % size;
                n->event_count -= used;
            }
        }
        NR(n, off) = ack;
        break;
    }
    case 0x120: case 0x128:
        if (config) {
            NR(n, off) = merged & (off == 0x120 ? 0xf0003 : 0xffff0007);
            n->counter_fraction = 0;
            can_reconfigure(n);
        }
        break;
    case 0x10c: case 0x11c: case 0x148:
    case 0x180: case 0x184: case 0x188: case 0x190: case 0x1a0:
    case 0x1ac: case 0x1b0: case 0x1bc: case 0x1c0: case 0x1c8: case 0x1f0:
        if (config) {
            NR(n, off) = merged;
            can_reconfigure(n);
        }
        break;
    case 0x110:
        if (CCCR(n) & 0x80) {
            NR(n, off) = (merged & 0x70) | 0x80;
        }
        break;
    case 0x124:
        if ((CR(n, 0x20) & 3) != 2) {
            CR(n, 0x24) = 0;
        }
        break;
    case 0x12c:
        if (!(CR(n, 0x28) & 6)) {
            CR(n, 0x2c) = CR(n, 0x28) >> 16;
        }
        break;
    case 0x20: case 0x24:
        NR(n, off) = merged & 0xfffc;
        break;
    case 0x50:
        NR(n, off) = merged;
        if (merged) {
            qemu_log_mask(LOG_UNIMP, "tc4x-can: CRE routing unsupported\n");
        }
        break;
    default:
        NR(n, off) = merged;
        break;
    }
    can_fifo_status(n);
    can_kick(n);
    can_counter_schedule(n);
    can_diag_register(n, off, true);
    can_diag_state(n, can_running(n));
}

static void can_write(void *opaque, hwaddr addr, uint64_t data, unsigned size)
{
    TC4xCanState *s = opaque;
    unsigned off = addr & ~3;
    uint32_t lanes = (UINT32_MAX >> (32 - size * 8)) << ((addr & 3) * 8);
    uint32_t value = (uint32_t)data << ((addr & 3) * 8);
    uint32_t old = REG(s, off), merged = (old & ~lanes) | value;
    for (unsigned i = 0; i < 4; i++) {
        can_counter_sync(&s->node[i]);
    }
    if (off >= 0x100 && off < 0x1100) {
        can_node_write(&s->node[(off - 0x100) / 0x400],
                       (off - 0x100) % 0x400, value, lanes);
    } else {
        switch (off) {
        case 0:
            REG(s, off) = (merged & 9) | ((merged & 1) << 1);
            can_schedule_reset(s);
            break;
        case 8: case 0x14:
            break;
        case 0xc:
            REG(s, off) = (merged & 0xf00) | (old & 1) | (value & 1);
            if ((REG(s, 0xc) & 1) && (REG(s, 0x10) & 1)) {
                can_request_kernel_reset(s);
            }
            break;
        case 0x10:
            REG(s, off) |= value & 1;
            if ((REG(s, 0xc) & 1) && (REG(s, 0x10) & 1)) {
                can_request_kernel_reset(s);
            }
            if (value & (1U << 31)) {
                REG(s, 0x14) = 0;
            }
            break;
        case 0x70:
            REG(s, off) = (old & 0x30ffffff) | (merged & 0xcf000000);
            if ((old & 0xc0000000) == 0xc0000000) {
                REG(s, off) = (REG(s, off) & ~0x200000ffU) |
                              (merged & 0x200000ff);
                if ((merged & RINIT) && !(old & (RINIT | RBUSY)) &&
                    s->reset_op != 1) {
                    REG(s, off) |= RBUSY;
                    s->reset_op = 2;
                    can_schedule_reset(s);
                }
            }
            break;
        default:
            REG(s, off) = merged;
            break;
        }
        for (unsigned i = 0; i < 4; i++) {
            can_kick(&s->node[i]);
            can_counter_schedule(&s->node[i]);
        }
    }
    can_irqs(s);
}

static void can_clock_changed(void *opaque, ClockEvent event)
{
    TC4xCanState *s = opaque;
    if (event == ClockPreUpdate) {
        for (unsigned i = 0; i < 4; i++) {
            can_tx_pause(&s->node[i]);
            can_counter_sync(&s->node[i]);
        }
        return;
    }
    can_schedule_reset(s);
    for (unsigned i = 0; i < 4; i++) {
        /* Normalize residual time when the new bit period is shorter. */
        can_counter_sync(&s->node[i]);
        can_kick(&s->node[i]);
        can_counter_schedule(&s->node[i]);
    }
    can_irqs(s);
}

static void can_reset(DeviceState *dev)
{
    TC4xCanState *s = TC4X_CAN(dev);
    memset(s->regs, 0, sizeof(s->regs));
    REG(s, 0) = 3;
    REG(s, 8) = 0x00b8c004;
    REG(s, 0x30) = 0x10000003;
    REG(s, 0x38) = UINT32_MAX;
    REG(s, 0x3c) = 0xff;
    REG(s, 0x40) = REG(s, 0x44) = 0x00ff00ff;
    s->reset_op = 0;
    s->reset_group_pending = s->reset_group_level = 0;
    timer_del(s->reset_timer);
    for (unsigned i = 0; i < 4; i++) {
        TC4xCanNode *n = &s->node[i];
        NR(n, 0) = 0x10000003;
        NR(n, 8) = UINT32_MAX;
        NR(n, 0xc) = 0xff;
        NR(n, 0x10) = NR(n, 0x14) = 0x00ff00ff;
        can_node_reset(n);
        can_diag_state(n, false);
    }
    can_irqs(s);
}

/* TC4Dx UM table 994. nBE writes are ignored even when the node APU
 * disallows writes. TXBRP is deliberately absent: its write uses PNi. */
static bool can_node_write_ignored(unsigned off)
{
    switch (off) {
    case 0x28: case 0x100: case 0x104: case 0x140: case 0x144:
    case 0x194: case 0x1a4: case 0x1b4: case 0x1c4:
    case 0x1d8: case 0x1dc: case 0x1f4:
    case 0x260: case 0x268: case 0x26c:
        return true;
    default:
        return off >= 0x270 && off < 0x2b0;
    }
}

static bool can_access_allowed(TC4xCanState *s, unsigned off,
                               MemTxAttrs attrs, bool write)
{
    const uint32_t *apu = &REG(s, 0x30);
    bool endinit = false, supervisor = false;

    if (s->tc39x_layout) {
        /* The TC3xx MCMCAN module in this model is a plain register file:
         * the TC4x access-protection unit (ACCEN/PROT/APU) does not exist
         * and its gating would reject the TC39x driver's own unlock
         * sequence, which is written to different offsets. */
        return true;
    }
    if (off == 0x18 || off == 0x1c) {
        return !write || !attrs.user;
    }
    if (off >= 0x30 && off <= 0x44) {
        return !write || (!attrs.user &&
                         tricore_prot_unlocked(REG(s, 0x1c), attrs));
    }
    if (off >= 0x100 && off < 0x1100) {
        unsigned node = (off - 0x100) / 0x400;
        unsigned local = (off - 0x100) % 0x400;

        if (local <= 0x14) {
            return !write || (!attrs.user &&
                             tricore_prot_unlocked(REG(s, 0x1c), attrs));
        }
        if (write && (can_node_write_ignored(local) || local == 0x2b0)) {
            return true; /* ATB writes are U, not PNi. */
        }
        /* ERRCTRL is the node-local register protected by shared P4. */
        if (local != 0x98) {
            apu = &REG(s, 0x100 + node * 0x400);
        }
        endinit = local == 0x20 || local == 0x24 || local == 0x50 ||
                  local == 0x54 || local == 0x90 || local == 0x94 ||
                  local == 0x98;
        supervisor = endinit;
    } else if (write) {
        if (off == 8 || off == 0x14) {
            return false;
        }
        endinit = off == 0 || off == 0xc || off == 0x10 || off == 0x88;
        supervisor = endinit || off == 4;
    }
    return tricore_apu_allowed(apu, attrs, write) &&
           (!write || ((!supervisor || !attrs.user) &&
                       (!endinit || tricore_prot_unlocked(REG(s, 0x18), attrs))));
}

static MemTxResult can_read_with_attrs(void *opaque, hwaddr addr,
                                      uint64_t *value, unsigned size,
                                      MemTxAttrs attrs)
{
    TC4xCanState *s = opaque;

    /* Check before a destructive TSU read clears timestamp status. */
    if (!can_access_allowed(s, addr & ~3ULL, attrs, false)) {
        return MEMTX_ERROR;
    }
    *value = can_read(s, addr, size);
    return MEMTX_OK;
}

static MemTxResult can_write_with_attrs(void *opaque, hwaddr addr,
                                       uint64_t value, unsigned size,
                                       MemTxAttrs attrs)
{
    TC4xCanState *s = opaque;
    unsigned off = addr & ~3ULL;
    unsigned shift = (addr & 3) * 8;
    uint32_t lanes = (UINT32_MAX >> (32 - size * 8)) << shift;
    uint32_t merged = (REG(s, off) & ~lanes) | ((value << shift) & lanes);
    int apu_index = -1;

    if (!can_access_allowed(s, off, attrs, true)) {
        return MEMTX_ERROR;
    }
    if (!s->tc39x_layout) {
        if (off == 0x18 || off == 0x1c) {
            return tricore_prot_write(&REG(s, off), merged, attrs) ?
                   MEMTX_OK : MEMTX_ERROR;
        }
        if (off >= 0x30 && off <= 0x44) {
            apu_index = (off - 0x30) / 4;
        } else if (off >= 0x100 && off < 0x1100) {
            unsigned local = (off - 0x100) % 0x400;

            if (can_node_write_ignored(local)) {
                return MEMTX_OK;
            }
            if (local <= 0x14) {
                apu_index = local / 4;
            }
        }
    }
    if (apu_index >= 0) {
        uint32_t mask = apu_index >= 4 ? 0x00ff00ff :
                        (apu_index & 1) ? 0xff : UINT32_MAX;

        REG(s, off) = merged & mask;
    } else {
        can_write(s, addr, value, size);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps can_ops = {
    .read_with_attrs = can_read_with_attrs,
    .write_with_attrs = can_write_with_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* UM 21.4.3.4 and 21.7.42/43: host accesses to each node's message
 * RAM range use that node's APU. START/END contain word addresses; include
 * every byte of the final word. START > END disables a range. Outside all
 * ranges no node APU applies. The RAM remains a migratable backing store;
 * internal CAN accesses do not acquire an external master's bus attributes.
 *
 * Hardware does not report overlapping configuration. Require permission
 * from every matching range. Conflicting overlapping APUs are not specified
 * by the public manual; this conservative combination is not silicon-verified.
 */
static bool can_ram_access_allowed(TC4xCanState *s, hwaddr addr, unsigned size,
                                   MemTxAttrs attrs, bool write)
{
    if (addr >= s->ram_size || size > s->ram_size - addr) {
        return false;
    }
    if (s->tc39x_layout) {
        /* TC3xx message RAM has no per-node APU windowing in this model. */
        return true;
    }
    for (unsigned node = 0; node < 4; node++) {
        unsigned base = 0x100 + node * 0x400;
        uint32_t start = REG(s, base + 0x20) & 0xfffc;
        uint32_t end = REG(s, base + 0x24) & 0xfffc;

        if (start <= end && addr <= (end | 3) && addr + size - 1 >= start &&
            !tricore_apu_allowed(&REG(s, base), attrs, write)) {
            return false;
        }
    }
    return true;
}

static MemTxResult can_ram_read_with_attrs(void *opaque, hwaddr addr,
                                          uint64_t *value, unsigned size,
                                          MemTxAttrs attrs)
{
    TC4xCanState *s = opaque;
    const uint8_t *ram = memory_region_get_ram_ptr(&s->ram);

    if (!can_ram_access_allowed(s, addr, size, attrs, false)) {
        return MEMTX_ERROR;
    }
    *value = 0;
    for (unsigned i = 0; i < size; i++) {
        *value |= (uint64_t)ram[addr + i] << (8 * i);
    }
    return MEMTX_OK;
}

static MemTxResult can_ram_write_with_attrs(void *opaque, hwaddr addr,
                                           uint64_t value, unsigned size,
                                           MemTxAttrs attrs)
{
    TC4xCanState *s = opaque;
    uint8_t *ram = memory_region_get_ram_ptr(&s->ram);

    if (!can_ram_access_allowed(s, addr, size, attrs, true)) {
        return MEMTX_ERROR;
    }
    for (unsigned i = 0; i < size; i++) {
        ram[addr + i] = value >> (8 * i);
    }
    memory_region_set_dirty(&s->ram, addr, size);
    return MEMTX_OK;
}

static const MemoryRegionOps can_ram_ops = {
    .read_with_attrs = can_ram_read_with_attrs,
    .write_with_attrs = can_ram_write_with_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
};

static void can_realize(DeviceState *dev, Error **errp)
{
    TC4xCanState *s = TC4X_CAN(dev);
    g_autofree char *path = object_get_canonical_path(OBJECT(s));
    g_autofree char *ram_name = g_strdup_printf("%s.ram", path);
    if (s->ram_size != 0x5000 && s->ram_size != 0x8000 &&
        s->ram_size != 0x9000) {
        error_setg(errp, "tc4x-can RAM must be 20, 32 or 36 KiB");
        return;
    }
    if (!memory_region_init_ram(&s->ram, OBJECT(s), ram_name,
                                 s->ram_size, errp)) {
        return;
    }
    memory_region_init_io(&s->ram_window, OBJECT(s), &can_ram_ops, s,
                          TYPE_TC4X_CAN "-ram-access", s->ram_size);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->ram_window);
    for (unsigned i = 0; i < 4; i++) {
        CanBusState *bus = s->node_bus[i] ? s->node_bus[i] : s->canbus;
        TC4xCanNode *n = &s->node[i];

        /* An unassigned port still has local pins: LOUT can connect its core
         * to the internal bus, but the otherwise empty port cannot ACK. */
        bus = bus ? bus : s->port_bus[i];
        can_bus_insert_client(bus, &n->client);
        can_bus_insert_client(bus, &n->bridge_external);
        can_bus_insert_client(s->internal_bus, &n->internal_client);
        can_bus_insert_client(s->internal_bus, &n->bridge_internal);
    }
}

static void can_unrealize(DeviceState *dev)
{
    TC4xCanState *s = TC4X_CAN(dev);
    for (unsigned i = 0; i < 4; i++) {
        can_bus_remove_client(&s->node[i].client);
        can_bus_remove_client(&s->node[i].internal_client);
        can_bus_remove_client(&s->node[i].bridge_external);
        can_bus_remove_client(&s->node[i].bridge_internal);
    }
}

static void can_init_done(void *opaque, int n, int level)
{
    TC4xCanState *s = TC4X_CAN(opaque);
    uint32_t *prot[] = { &REG(s, 0x18), &REG(s, 0x1c) };

    if (level) {
        for (unsigned i = 0; i < ARRAY_SIZE(prot); i++) {
            if (!(*prot[i] & 7)) {
                *prot[i] |= 6;
            }
        }
    }
}

static void can_init(Object *obj)
{
    TC4xCanState *s = TC4X_CAN(obj);
    memory_region_init_io(&s->mmio, obj, &can_ops, s, TYPE_TC4X_CAN, 0x2000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned i = 0; i < 16; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
    s->internal_bus = CAN_BUS(object_new(TYPE_CAN_BUS));
    object_property_add_child(obj, "internal-bus", OBJECT(s->internal_bus));
    object_unref(OBJECT(s->internal_bus));
    for (unsigned i = 0; i < 4; i++) {
        TC4xCanNode *n = &s->node[i];
        g_autofree char *name = g_strdup_printf("port-bus%u", i);

        s->port_bus[i] = CAN_BUS(object_new(TYPE_CAN_BUS));
        object_property_add_child(obj, name, OBJECT(s->port_bus[i]));
        object_unref(OBJECT(s->port_bus[i]));
        n->module = s;
        n->index = i;
        n->client.info = &can_client_info;
        n->client.fd_mode = true;
        n->internal_client.info = &can_internal_client_info;
        n->internal_client.fd_mode = true;
        n->bridge_external.info = &can_bridge_external_info;
        n->bridge_external.fd_mode = true;
        n->bridge_internal.info = &can_bridge_internal_info;
        n->bridge_internal.fd_mode = true;
        n->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, can_tx, n);
        n->counter_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, can_counter_tick, n);
    }
    qdev_init_gpio_in_named(DEVICE(obj), can_init_done,
                            "init-done", 1);
    qdev_init_gpio_in_named(DEVICE(s), can_timer_trigger, "timer-trigger", 12);
    qdev_init_gpio_in_named(DEVICE(s), can_reset_group, "reset-group", 4);
    s->reset_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, can_reset_tick, s);
    s->fmcan = qdev_init_clock_in(DEVICE(s), "fmcan", can_clock_changed,
                                  s, ClockPreUpdate | ClockUpdate);
    s->fmcanh = qdev_init_clock_in(DEVICE(s), "fmcanh", can_clock_changed,
                                   s, ClockPreUpdate | ClockUpdate);
}

static void can_finalize(Object *obj)
{
    TC4xCanState *s = TC4X_CAN(obj);
    timer_free(s->reset_timer);
    for (unsigned i = 0; i < 4; i++) {
        timer_free(s->node[i].timer);
        timer_free(s->node[i].counter_timer);
    }
}

static const VMStateDescription vmstate_can_node = {
    .name = "tc4x-can/node", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, TC4xCanNode),
        VMSTATE_UINT8_ARRAY(rx_get, TC4xCanNode, 2),
        VMSTATE_UINT8_ARRAY(rx_put, TC4xCanNode, 2),
        VMSTATE_UINT8_ARRAY(rx_count, TC4xCanNode, 2),
        VMSTATE_UINT8(event_get, TC4xCanNode),
        VMSTATE_UINT8(event_put, TC4xCanNode),
        VMSTATE_UINT8(event_count, TC4xCanNode),
        VMSTATE_UINT8(tx_get, TC4xCanNode),
        VMSTATE_UINT8(tx_put, TC4xCanNode),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_can_counters = {
    .name = "tc4x-can/counters", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(counter_timer, TC4xCanNode),
        VMSTATE_INT64(counter_epoch, TC4xCanNode),
        VMSTATE_UINT64(counter_fraction, TC4xCanNode),
        VMSTATE_UINT16(tx_timestamp, TC4xCanNode),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_can_external = {
    .name = "tc4x-can/external", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(external_fraction, TC4xCanNode),
        VMSTATE_UINT16(external_timestamp, TC4xCanNode),
        VMSTATE_UINT8_ARRAY(trigger_level, TC4xCanNode, 3),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_can_tsu = {
    .name = "tc4x-can/tsu", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(tsu_fraction, TC4xCanNode),
        VMSTATE_UINT32(tx_tsu_timestamp, TC4xCanNode),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_can_tx_trigger = {
    .name = "tc4x-can/tx-trigger", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(tx_trigger_count, TC4xCanNode, 3),
        VMSTATE_UINT64_ARRAY(tx_trigger_fraction, TC4xCanNode, 3),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_can_rx_timeout = {
    .name = "tc4x-can/rx-timeout", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(rx_timeout_count, TC4xCanNode),
        VMSTATE_UINT64(rx_timeout_fraction, TC4xCanNode),
        VMSTATE_UINT32(rx_timeout_pending, TC4xCanNode),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_can_tx_frame = {
    .name = "tc4x-can/tx-frame", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(tx_stage, TC4xCanNode),
        VMSTATE_UINT8(tx_slot, TC4xCanNode),
        VMSTATE_BOOL(tx_cancelled, TC4xCanNode),
        VMSTATE_UINT32(tx_id, TC4xCanNode),
        VMSTATE_UINT32(tx_info, TC4xCanNode),
        VMSTATE_UINT8_ARRAY(tx_data, TC4xCanNode, 64),
        VMSTATE_UINT64(tx_ticks_left, TC4xCanNode),
        VMSTATE_INT64(tx_epoch, TC4xCanNode),
        VMSTATE_END_OF_LIST()
    },
};

static int can_post_load(void *opaque, int version_id)
{
    TC4xCanState *s = opaque;
    if (s->reset_op > 2 || s->reset_group_pending > 15 ||
        s->reset_group_level > 15 || (s->reset_group_pending && s->reset_op != 1)) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < 4; i++) {
        TC4xCanNode *n = &s->node[i];
        if (version_id < 7) {
            /* Legacy streams never latched a frame. Keep their saved timer
             * as the selection event, then time a complete actual frame. */
            n->tx_stage = timer_pending(n->timer) ? 1 : 0;
            n->tx_slot = 0;
            n->tx_cancelled = false;
            n->tx_ticks_left = 0;
            n->tx_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        if (n->tx_stage > 3 || n->tx_slot >= 32 || n->tx_epoch < 0 ||
            n->tx_ticks_left > 300000000ULL ||
            (n->tx_cancelled && n->tx_stage != 2) ||
            (n->tx_stage == 2 && !(TXBRP(n) & (1U << n->tx_slot)))) {
            return -EINVAL;
        }
        if (version_id < 6) {
            NR(n, 0x48) &= RX_TE | RX_TEIE | 0xffff;
            n->rx_timeout_count = NR(n, 0x48) & 0xffff;
            n->rx_timeout_fraction = 0;
            n->rx_timeout_pending = IR(n) & CR(n, 0x54) & RX_EVENTS;
        }
        if (version_id < 5) {
            for (unsigned j = 0; j < 3; j++) {
                NR(n, 0x3c + 4 * j) = (NR(n, 0x3c + 4 * j) & 0x0100ffff) |
                                      ((j + 1) << 16);
                n->tx_trigger_count[j] = NR(n, 0x3c + 4 * j) & 0xffff;
                n->tx_trigger_fraction[j] = 0;
            }
        }
        if (version_id < 4) {
            n->tsu_fraction = 0;
            n->tx_tsu_timestamp = 0;
            CR(n, 0x160) = 0x10081114;
            CR(n, 0x164) &= n->index ? 0xff07 : 0xff05;
            CR(n, 0x168) = 0;
            CR(n, 0x16c) = 0xe000;
            for (unsigned j = 0; j < 17; j++) {
                CR(n, 0x170 + j * 4) = 0;
            }
        }
        if (version_id < 3) {
            n->external_fraction = 0;
            n->external_timestamp = 0;
            memset(n->trigger_level, 0, sizeof(n->trigger_level));
        }
        if (version_id < 2) {
            n->counter_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            n->counter_fraction = 0;
            n->tx_timestamp = 0;
            CR(n, 0x24) &= 0xffff;
            CR(n, 0x2c) &= 0xffff;
            can_counter_schedule(n);
        }
        if (n->counter_epoch < 0 || CR(n, 0x24) > 0xffff ||
            CR(n, 0x2c) > 0xffff) {
            return -EINVAL;
        }
        for (unsigned f = 0; f < 2; f++) {
            unsigned size = rx_size(n, f);
            if (n->rx_count[f] > size || n->rx_get[f] >= MAX(size, 1) ||
                n->rx_put[f] >= MAX(size, 1)) {
                return -EINVAL;
            }
        }
        unsigned size = MIN((CR(n, 0xf0) >> 16) & 63, 32);
        if (n->event_count > size || n->event_get >= MAX(size, 1) ||
            n->event_put >= MAX(size, 1) || n->tx_get > 32 || n->tx_put > 32) {
            return -EINVAL;
        }
        /* Older streams contain TEC/REC but did not derive EP/EW. Rebuild
         * those levels without inventing a new transition interrupt. */
        CR(n, 0x44) = (CR(n, 0x44) & ~0x60U) | can_error_levels(n);
        can_fifo_status(n);
        if (version_id < 6) {
            can_counter_schedule(n);
        }
    }
    can_irqs(s);
    return 0;
}

static int can_pre_load(void *opaque)
{
    TC4xCanState *s = opaque;

    s->reset_group_pending = s->reset_group_level = 0;
    return 0;
}

static bool can_reset_group_needed(void *opaque)
{
    TC4xCanState *s = opaque;

    return s->reset_group_pending || s->reset_group_level;
}

static const VMStateDescription vmstate_can_reset_group = {
    .name = "tc4x-can/reset-group", .version_id = 1, .minimum_version_id = 1,
    .needed = can_reset_group_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(reset_group_pending, TC4xCanState),
        VMSTATE_UINT8(reset_group_level, TC4xCanState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_can = {
    .name = TYPE_TC4X_CAN, .version_id = 7, .minimum_version_id = 1,
    .pre_load = can_pre_load,
    .post_load = can_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fmcan, TC4xCanState),
        VMSTATE_CLOCK(fmcanh, TC4xCanState),
        VMSTATE_TIMER_PTR(reset_timer, TC4xCanState),
        VMSTATE_UINT8(reset_op, TC4xCanState),
        VMSTATE_UINT32_ARRAY(regs, TC4xCanState, 0x2000 / 4),
        VMSTATE_STRUCT_ARRAY(node, TC4xCanState, 4, 1,
                             vmstate_can_node, TC4xCanNode),
        VMSTATE_STRUCT_ARRAY(node, TC4xCanState, 4, 2,
                             vmstate_can_counters, TC4xCanNode),
        VMSTATE_STRUCT_ARRAY(node, TC4xCanState, 4, 3,
                             vmstate_can_external, TC4xCanNode),
        VMSTATE_STRUCT_ARRAY(node, TC4xCanState, 4, 4,
                             vmstate_can_tsu, TC4xCanNode),
        VMSTATE_STRUCT_ARRAY(node, TC4xCanState, 4, 5,
                             vmstate_can_tx_trigger, TC4xCanNode),
        VMSTATE_STRUCT_ARRAY(node, TC4xCanState, 4, 6,
                             vmstate_can_rx_timeout, TC4xCanNode),
        VMSTATE_STRUCT_ARRAY(node, TC4xCanState, 4, 7,
                             vmstate_can_tx_frame, TC4xCanNode),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_can_reset_group, NULL
    },
};

static const Property can_properties[] = {
    DEFINE_PROP_UINT32("ram-size", TC4xCanState, ram_size, 0x5000),
    DEFINE_PROP_UINT32("diag-id", TC4xCanState, diag_id, UINT32_MAX),
    /* M_CAN CREL: TC4x reports 3.3.0; the TC3xx (TC39x) Vector driver only
     * accepts a 3.2.x or 3.1.5 core, so the TC39x SoC instantiates these
     * devices with 0x32081114. */
    DEFINE_PROP_UINT32("crel", TC4xCanState, crel, 0x33081114),
    DEFINE_PROP_BOOL("tc39x-layout", TC4xCanState, tc39x_layout, false),
    DEFINE_PROP_LINK("canbus", TC4xCanState, canbus,
                     TYPE_CAN_BUS, CanBusState *),
    DEFINE_PROP_LINK("canbus0", TC4xCanState, node_bus[0],
                     TYPE_CAN_BUS, CanBusState *),
    DEFINE_PROP_LINK("canbus1", TC4xCanState, node_bus[1],
                     TYPE_CAN_BUS, CanBusState *),
    DEFINE_PROP_LINK("canbus2", TC4xCanState, node_bus[2],
                     TYPE_CAN_BUS, CanBusState *),
    DEFINE_PROP_LINK("canbus3", TC4xCanState, node_bus[3],
                     TYPE_CAN_BUS, CanBusState *),
};

static void can_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = can_realize;
    dc->unrealize = can_unrealize;
    dc->vmsd = &vmstate_can;
    device_class_set_legacy_reset(dc, can_reset);
    device_class_set_props(dc, can_properties);
}

static const TypeInfo can_info = {
    .name = TYPE_TC4X_CAN, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xCanState), .instance_init = can_init,
    .instance_finalize = can_finalize, .class_init = can_class_init,
};

static void can_register_types(void)
{
    type_register_static(&can_info);
}
type_init(can_register_types)
