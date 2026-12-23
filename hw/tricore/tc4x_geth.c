/*
 * TC4Z GETH, using the TC4ZxA IfxGeth register layout and TC4x DMA rings.
 * The old TriCore Ethernet prototype has an incompatible register interface.
 * Functional MAC0 packet DMA; PHY electrical behavior, TSN, enhanced
 * descriptors, and access protection are not modeled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_lmu.h"
#include "hw/tricore/tc4x_cpu.h"
#include "hw/tricore/tc4x_geth.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include <zlib.h>
#include "trace.h"

#define DMA_MODE (0xf000 / 4)
#define REG(s, off) ((s)->core[(off) / 4])
#define CH(s, n, off) REG(s, 0xf100 + (n) * 0x80 + (off))
#define DESC_OWN BIT(31)
#define DESC_CTXT BIT(30)
#define DESC_FD BIT(29)
#define DESC_LD BIT(28)
#define DMA_TI BIT(0)
#define DMA_TBU BIT(2)
#define DMA_RI BIT(6)
#define DMA_RBU BIT(7)
#define DMA_DDE BIT(9)
#define DMA_FBE BIT(12)
#define DMA_CDE BIT(13)
#define DMA_AIS BIT(14)
#define DMA_NIS BIT(15)
#define TS_COMMANDS (BIT(2) | BIT(3) | BIT(5))
#define MDIO_BUSY BIT(22)
#define MDIO_COMPLETE BIT(12)
#define MDIO_REG(m, off) REG((m)->owner, (m)->port * 0x2000 + (off))
#define RX_SERVICE_TIMEOUT_NS (20 * 1000 * 1000)
/* Receiver service cadence, independent of the physical wire rate. */
#define RX_SERVICE_RESUME_NS (250 * 1000)

static void geth_schedule_dma(TC4xGethState *s);
static bool geth_reset_pending(TC4xGethState *s);
static void geth_update_irq(TC4xGethState *s);
static void geth_mdio_sync(TC4xGethMdio *m, int64_t now);


/* Diagnostic only: BQL-serialized, bounded, no guest-memory reads. */
static void geth_reset_trace(TC4xGethState *s, const char *event,
                            hwaddr offset, uint64_t value)
{
    static gsize initialized;
    static bool enabled;
    static unsigned count;
    if (g_once_init_enter(&initialized)) {
        const char *option = getenv("TC4X_GETH_RESET_TRACE");
        enabled = option && !strcmp(option, "1");
        g_once_init_leave(&initialized, 1);
    }
    if (!enabled || count >= 256) {
        return;
    }
    fprintf(stderr, "GETHRESET seq=%u event=%s host_ns=%" PRId64
            " virtual_ns=%" PRId64 " cpu=%d pc=%" PRIx64
            " off=%" HWADDR_PRIx " value=%" PRIx64
            " clc=%08x rst0=%08x rst1=%08x mode=%08x mac=%08x"
            " base=%08x head=%08x tail=%08x pending=%02x"
            " ctrl=%08x txctl=%08x rxctl=%08x txlen=%08x rxlen=%08x"
            " ie=%08x rxbase=%08x txsts=%08x macrx=%08x"
            " bctl=%08x bmap=%08x txq0=%08x txq1=%08x clock=%" PRIu64
            " gwra=%08x gwrb=%08x grda=%08x grdb=%08x"
            " gvm=%08x gprs=%08x m0wra=%08x m1wra=%08x\n",
            count++, event, qemu_clock_get_ns(QEMU_CLOCK_HOST),
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
            current_cpu ? current_cpu->cpu_index : -1,
            current_cpu ? (uint64_t)CPU_GET_CLASS(current_cpu)->get_pc(current_cpu) : UINT64_C(0),
            offset, value, s->clc, s->rst[0], s->rst[1],
            s->core[DMA_MODE], REG(s, 0), CH(s, 0, 0x14),
            CH(s, 0, 0x44), CH(s, 0, 0x24), s->tx_pending,
            CH(s, 0, 0), CH(s, 0, 4), CH(s, 0, 8),
            CH(s, 0, 0x30), CH(s, 0, 0x34), CH(s, 0, 0x38),
            CH(s, 0, 0x1c), CH(s, 0, 0x60), REG(s, 4),
            REG(s, 0xe00c), REG(s, 0xe010),
            REG(s, 0x1100), REG(s, 0x1180),
            (uint64_t)clock_get_hz(s->fgeth),
            s->accen[0], s->accen[1], s->accen[2], s->accen[3],
            s->accen[4], s->accen[5], s->accen[8], s->accen[16]);
}

static bool geth_clocked(TC4xGethState *s)
{
    return !(s->clc & 2) && clock_get(s->fgeth);
}

static bool geth_mdio_clocked(TC4xGethMdio *m)
{
    return geth_clocked(m->owner) && (m->owner->macen & BIT(m->port)) &&
           !geth_reset_pending(m->owner);
}

static bool geth_mdio_read_frame(TC4xGethMdio *m)
{
    return m->read && m->frame_index + 1 == m->frame_count;
}

/*
 * Minimal Clause-45 response for the board-level 88Q5152 management path.
 * The CP first polls register 0 for completion and then reads register
 * 0x8001 for the TC10 initialization result.  Keep this behind a board
 * option until the complete external switch model is available.
 */
static bool geth_mdio_88q5152_read(TC4xGethMdio *m, uint16_t *value)
{
    uint32_t address, command;
    unsigned dev, port, opcode;
    uint16_t reg;

    if (!getenv("TC4X_MDIO_88Q5152") || m->frame_count != 2) {
        return false;
    }

    address = m->frames[0];
    command = m->frames[1];
    dev = (address >> 18) & 31;
    port = (address >> 23) & 31;
    reg = address & 0xffff;
    opcode = (command >> 28) & 15;
    if (dev != 3 || port != 8 || opcode != 3) {
        return false;
    }

    *value = reg == 0x8001 ? 0xc801 : 0;
    return true;
}

/* Logical SMA pins, before HSPHY/pad routing. A released input is pulled up. */
static void geth_mdio_pins(TC4xGethMdio *m)
{
    int body = (int)m->bit - m->preamble;
    bool oe = m->active && !(geth_mdio_read_frame(m) && body >= 14);
    bool data = !m->active || body < 0 || !oe ||
                ((m->frames[m->frame_index] >> (31 - body)) & 1);
    qemu_irq *pins = m->owner->mdio_pins + m->port * 3;

    qemu_set_irq(pins[1], data);
    qemu_set_irq(pins[2], oe);
    qemu_set_irq(pins[0], m->mdc);
}

/* Keep the remaining CSR cycles, including their fractional phase, on gates. */
static void geth_mdio_stop(TC4xGethMdio *m)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    geth_mdio_sync(m, now);
    if (timer_pending(m->timer)) {
        uint64_t elapsed = MAX(now - m->epoch, 0);
        uint64_t lo = elapsed << 32, hi = elapsed >> 32;

        lo += m->fraction;
        hi += lo < m->fraction;
        if (now >= timer_expire_time_ns(m->timer) || hi >= m->period) {
            m->remaining = m->fraction = 0;
        } else {
            m->fraction = divu128(&lo, &hi, m->period);
            if (lo >= m->remaining) {
                m->remaining = m->fraction = 0;
            } else {
                m->remaining -= lo;
            }
        }
    }
    timer_del(m->timer);
}

static int64_t geth_mdio_deadline(TC4xGethMdio *m)
{
    uint64_t lo, hi, ns;

    mulu64(&lo, &hi, m->remaining, m->period);
    hi -= lo < m->fraction;
    lo -= m->fraction;
    ns = (hi << 32) + (lo >> 32) + !!(lo & UINT32_MAX);
    return m->epoch + MIN((uint64_t)(INT64_MAX - m->epoch), MAX(1, ns));
}

/* Analysis: coalesce unobserved wire edges, retain the exact final edge. */
static int64_t geth_mdio_event_deadline(TC4xGethMdio *m)
{
    static int enabled = -1;
    int64_t first = geth_mdio_deadline(m);
    qemu_irq *pins = m->owner->mdio_pins + m->port * 3;
    uint64_t lo, hi, half_ns, extra;
    unsigned bits, edges;
    if (enabled == -1) { enabled = getenv("TC4X_MDIO_BATCH") != NULL; }
    if (!enabled || pins[0] || pins[1] || pins[2]) { return first; }
    bits = (m->frame_count - m->frame_index) * (m->preamble + 32) - m->bit;
    edges = 2 * bits - m->mdc;
    mulu64(&lo, &hi, m->half_divider, m->period);
    half_ns = (hi << 32) + (lo >> 32) + !!(lo & UINT32_MAX);
    half_ns = MAX(half_ns, 1);
    extra = edges - 1;
    if (extra && half_ns > (INT64_MAX - first) / extra) { return INT64_MAX; }
    return first + extra * half_ns;
}

static void geth_mdio_schedule_at(TC4xGethMdio *m, int64_t now)
{
    uint64_t lo, hi, period;

    if (!m->active || !geth_mdio_clocked(m) || timer_pending(m->timer)) {
        return;
    }
    period = clock_get(m->owner->fgeth);
    if (m->period && m->period != period) {
        mulu64(&lo, &hi, m->fraction, period);
        divu128(&lo, &hi, m->period);
        m->fraction = lo;
    }
    m->period = period;
    m->epoch = now;
    timer_mod(m->timer, geth_mdio_event_deadline(m));
}

static void geth_mdio_schedule(TC4xGethMdio *m)
{
    geth_mdio_schedule_at(m, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static void geth_mdio_done(TC4xGethMdio *m)
{
    if (m->read) {
        unsigned phy = (MDIO_REG(m, 0x200) >> 16) & 31;
        uint32_t old = MDIO_REG(m, 0x21c);
        bool ack = m->ack;
        uint16_t received = m->received;

        if (geth_mdio_88q5152_read(m, &received)) {
            ack = true;
        }
        MDIO_REG(m, 0x204) = (MDIO_REG(m, 0x204) & ~0xffffu) | received;
        MDIO_REG(m, 0x21c) = (old & ~BIT(phy)) | (ack ? BIT(phy) : 0);
        if (old != MDIO_REG(m, 0x21c)) {
            m->status[phy / 4] |= BIT(phy % 4);
        }
    }
    MDIO_REG(m, 0x204) &= ~MDIO_BUSY;
    m->status[0] |= MDIO_COMPLETE;
    m->active = m->mdc = false;
    m->remaining = m->fraction = 0;
    geth_update_irq(m->owner);
}

static void geth_mdio_edge(void *opaque)
{
    TC4xGethMdio *m = opaque;
    int body = (int)m->bit - m->preamble;
    int64_t edge = geth_mdio_deadline(m);

    if (!m->active || !geth_mdio_clocked(m)) {
        return;
    }
    m->mdc = !m->mdc;
    if (m->mdc) {
        /* Sample read turnaround/data at the rising edge. */
        if (geth_mdio_read_frame(m)) {
            if (body == 15) {
                m->ack = !m->input;
            } else if (body >= 16) {
                m->received = (m->received << 1) | m->input;
            }
        }
        geth_mdio_pins(m);
    } else {
        /* Lower MDC before changing the data for the following bit. */
        qemu_set_irq(m->owner->mdio_pins[m->port * 3], 0);
        if (++m->bit == m->preamble + 32) {
            m->bit = 0;
            if (++m->frame_index == m->frame_count) {
                geth_mdio_done(m);
            }
        }
        geth_mdio_pins(m);
    }
    if (m->active) {
        m->remaining = m->half_divider;
        m->fraction = 0;
        /* Host dispatch latency must not lengthen each MDC half-cycle. */
        geth_mdio_schedule_at(m, edge);
    }
}

static void geth_mdio_sync(TC4xGethMdio *m, int64_t now)
{
    /* MMIO/clock updates can precede the overdue timer callback. Deliver
     * elapsed pin edges in order before inspecting or gating the engine.
     * One command has at most two 64-bit frames, hence 256 half-cycles. */
    if (getenv("TC4X_MDIO_TRACE") && m->active) {
        fprintf(stderr, "MDIOTRACE sync now=%" PRId64 " dl=%" PRId64
                " pend=%d clk_ns=%" PRId64 " clc=%x\n", now,
                timer_pending(m->timer) ? geth_mdio_deadline(m) : -1,
                timer_pending(m->timer), clock_get(m->owner->fgeth),
                m->owner->clc);
    }
    while (m->active && geth_mdio_clocked(m) && timer_pending(m->timer) &&
           geth_mdio_deadline(m) <= now) {
        timer_del(m->timer);
        geth_mdio_edge(m);
    }
}

static void geth_mdio_timer(void *opaque)
{
    TC4xGethMdio *m = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    geth_mdio_edge(m);
    geth_mdio_sync(m, now);
}

static void geth_mdio_start(TC4xGethMdio *m)
{
    static const unsigned dividers[] = { 62, 102, 122, 142, 162, 202 };
    uint32_t command = MDIO_REG(m, 0x204), address = MDIO_REG(m, 0x200);
    unsigned cmd = (command >> 16) & 3, cr = (command >> 19) & 7;
    unsigned phy = (address >> 16) & 31, dev = (address >> 21) & 31;
    bool c22 = MDIO_REG(m, 0x220) & BIT(phy);
    bool address_frame = !c22 && !(command & BIT(18));
    unsigned opcode = c22 && cmd != 1 ? 2 : cmd;

    if (!cmd || (!(command & BIT(31)) && cr >= ARRAY_SIZE(dividers))) {
        qemu_log_mask(LOG_GUEST_ERROR, "tc4x-geth: reserved MDIO command/clock\n");
        return; /* Undefined encoding: no fabricated completion. Reset recovers. */
    }
    m->half_divider = command & BIT(31) ? cr + 2 : dividers[cr] / 2;
    m->frame_count = 1 + address_frame;
    m->frames[0] = (phy << 23) | (dev << 18) | BIT(17) | (address & 0xffff);
    m->frames[address_frame] = (c22 ? BIT(30) : 0) | (opcode << 28) |
                              (phy << 23) | ((c22 ? address & 31 : dev) << 18) |
                              BIT(17) | (command & 0xffff);
    m->read = cmd != 1;
    m->preamble = command & BIT(30) ? 1 : 32;
    m->frame_index = m->bit = 0;
    m->received = 0;
    m->ack = m->mdc = false;
    m->active = true;
    m->remaining = m->half_divider;
    m->fraction = m->period = 0;
    geth_mdio_pins(m);
    if (getenv("TC4X_MDIO_TRACE")) {
        fprintf(stderr, "MDIOTRACE start clk_ns=%" PRId64 " clc=%x macen=%x "
                "hd=%u frames=%u read=%d preamble=%u\n",
                clock_get(m->owner->fgeth), m->owner->clc,
                m->owner->macen, m->half_divider,
                m->frame_count, m->read, m->preamble);
    }
    geth_mdio_schedule(m);
}

static void geth_mdio_input(void *opaque, int port, int level)
{
    TC4xGethState *s = opaque;
    geth_mdio_sync(&s->mdio[port], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    s->mdio[port].input = level != 0;
}

static void geth_mdio_reset(TC4xGethMdio *m)
{
    timer_del(m->timer);
    memset(m->frames, 0, sizeof(m->frames));
    memset(m->status, 0, sizeof(m->status));
    memset(m->enable, 0, sizeof(m->enable));
    m->active = m->mdc = m->read = m->ack = false;
    m->received = m->frame_count = m->frame_index = m->bit = 0;
    m->preamble = m->half_divider = 0;
    m->remaining = m->fraction = m->period = 0;
    m->epoch = 0;
    geth_mdio_pins(m);
}

static bool geth_mdio_reg(hwaddr offset)
{
    if (offset < 0x10000 || offset >= 0x14000) {
        return false;
    }
    switch (offset & 0x1ffc) {
    case 0xb0: case 0x200: case 0x204: case 0x214: case 0x218:
    case 0x21c: case 0x220: case 0x224: case 0x290: case 0x1020:
        return true;
    default:
        return false;
    }
}

static uint32_t geth_mdio_read(TC4xGethState *s, hwaddr offset, unsigned size)
{
    TC4xGethMdio *m = &s->mdio[(offset - 0x10000) / 0x2000];
    unsigned group = MDIO_REG(m, 0x224) & 7, shift = (offset & 3) * 8;
    uint32_t mask = MAKE_64BIT_MASK(shift, size * 8), value;
    unsigned reg = offset & 0x1ffc;

    geth_mdio_sync(m, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));

    if (reg == 0x214) {
        value = m->status[group];
        if (!(MDIO_REG(m, 0x290) & 1)) {
            m->status[group] &= ~mask;
            geth_update_irq(s);
        }
    } else if (reg == 0x218) {
        value = m->enable[group];
    } else {
        value = MDIO_REG(m, reg);
    }
    return (value & mask) >> shift;
}

static void geth_mdio_write(TC4xGethState *s, hwaddr offset, uint32_t value,
                            unsigned size)
{
    TC4xGethMdio *m = &s->mdio[(offset - 0x10000) / 0x2000];
    unsigned reg = offset & 0x1ffc, group = MDIO_REG(m, 0x224) & 7;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = MAKE_64BIT_MASK(shift, size * 8), mask;

    geth_mdio_sync(m, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));

    value <<= shift;
    switch (reg) {
    case 0x200: case 0x204:
        if (MDIO_REG(m, 0x204) & MDIO_BUSY) {
            qemu_log_mask(LOG_GUEST_ERROR,
                "tc4x-geth: MDIO command write while busy cpu=%d "
                "pc=0x%" PRIx64 " port=%u reg=0x%x value=0x%08x "
                "current=0x%08x control=0x%08x lanes=0x%08x\n",
                current_cpu ? current_cpu->cpu_index : -1,
                current_cpu ? (uint64_t)CPU_GET_CLASS(current_cpu)->get_pc(current_cpu) : 0,
                (unsigned)(m - s->mdio), reg, value, MDIO_REG(m, reg),
                MDIO_REG(m, 0x204), lanes);
            return;
        }
        mask = reg == 0x200 ? 0x03ffffff : 0xc07fffff;
        break;
    case 0x214:
        if (MDIO_REG(m, 0x290) & 1) {
            m->status[group] &= ~value;
            geth_update_irq(s);
        }
        return;
    case 0x218:
        mask = group ? 0xfff : 0x3fff;
        m->enable[group] = ((m->enable[group] & ~lanes) | value) & mask;
        geth_update_irq(s);
        return;
    case 0x220: mask = UINT32_MAX; break;
    case 0x224: mask = 7; break;
    case 0x290:
        /* Only RCWE is implemented; SEEN/reserved-access checking is separate. */
        mask = 1;
        if (value & BIT(8)) {
            qemu_log_mask(LOG_UNIMP, "tc4x-geth: CSR SEEN not implemented\n");
        }
        break;
    default: return; /* Read-only interrupt summaries/connect status. */
    }
    MDIO_REG(m, reg) = ((MDIO_REG(m, reg) & ~lanes) | value) & mask;
    if (reg == 0x204 && (MDIO_REG(m, reg) & MDIO_BUSY)) {
        geth_mdio_start(m);
    }
}

static void geth_update_irq(TC4xGethState *s)
{
    uint32_t summary = 0;
    unsigned mode = (REG(s, 0xf000) >> 12) & 3;
    bool common = false;

    for (unsigned n = 0; n < TC4X_GETH_CHANNELS; n++) {
        uint32_t enabled = CH(s, n, 0x60) & CH(s, n, 0x38);
        bool normal = enabled & DMA_NIS;
        bool abnormal = enabled & DMA_AIS;
        for (unsigned rx = 0; rx < 2; rx++) {
            unsigned line = n + rx * 8;
            bool level = (mode == 1 || mode == 2) &&
                         (CH(s, n, 0x60) & (rx ? DMA_RI : DMA_TI));
            if (level != s->irq_level[line]) {
                s->irq_level[line] = level;
                qemu_set_irq(s->irq[line], level);
            }
        }
        summary |= (normal || abnormal) << n;
        common |= abnormal || (normal && (mode == 0 || (enabled & DMA_TBU)));
    }
    for (unsigned p = 0; p < 2; p++) {
        TC4xGethMdio *m = &s->mdio[p];
        bool status = false, enabled = false;

        for (unsigned g = 0; g < 8; g++) {
            status |= m->status[g] != 0;
            enabled |= (m->status[g] & m->enable[g]) != 0;
        }
        MDIO_REG(m, 0xb0) = status ? BIT(1) : 0;
        MDIO_REG(m, 0x1020) = enabled ? BIT(16) : 0;
        summary |= enabled ? BIT(17) : 0;
        common |= enabled;
    }
    REG(s, 0xf008) = summary;
    if (common != s->irq_level[20]) {
        s->irq_level[20] = common;
        qemu_set_irq(s->irq[20], common);
    }
}

static void geth_event(TC4xGethState *s, unsigned n, uint32_t bits)
{
    unsigned mode = (REG(s, 0xf000) >> 12) & 3;
    uint32_t enabled = bits & CH(s, n, 0x38);

    bits &= ~(DMA_NIS | DMA_AIS);
    if (enabled & (DMA_TI | DMA_RI | DMA_TBU)) {
        bits |= DMA_NIS;
    }
    if (enabled & 0x3382) {
        bits |= DMA_AIS;
    }
    CH(s, n, 0x60) |= bits;
    for (unsigned rx = 0; rx < 2; rx++) {
        unsigned line = n + rx * 8;
        /*
         * Per-channel completion outputs depend on descriptor IOC, not on
         * the enables which gate the common sbd_intr_o interrupt.
         */
        if (bits & (rx ? DMA_RI : DMA_TI)) {
            if (mode == 0) {
                qemu_irq_pulse(s->irq[line]);
            } else if (mode == 2 && s->irq_level[line]) {
                s->irq_level[line] = false;
                qemu_set_irq(s->irq[line], 0);
            }
        }
    }
    geth_update_irq(s);
}

static bool geth_tx_connected(TC4xGethState *s, unsigned n)
{
    uint32_t control = REG(s, 0xe00c), map = REG(s, 0xe010);
    for (unsigned q = 0; q < 8; q++) {
        if ((control & BIT(q + 24)) && !(control & BIT(q)) &&
            ((map >> (4 * q)) & 15) == n &&
            ((REG(s, 0x1100 + q * 0x80) >> 2) & 3)) {
            return true;
        }
    }
    return false;
}

/*
 * DMA accepts RAM/ROM and the explicitly identified LMU memory window.
 * Arbitrary peripheral MMIO is forbidden to prevent recursive dispatch.
 */
static MemTxAttrs geth_dma_attrs(unsigned channel)
{
    /* GETH UM table 679: both descriptors and payload use the channel TAG.
     * GETH has no configurable VM/PRS master extension in the TC4Z SFRs. */
    return (MemTxAttrs) { .requester_id = 48 + channel };
}

static bool geth_dma_valid(unsigned n, uint32_t address, size_t size, bool write)
{
    hwaddr translated, length = size;
    MemoryRegion *mr;

    if (!size || (uint64_t)address + size > (1ULL << 32)) {
        return false;
    }
    mr = address_space_translate(&address_space_memory, address, &translated,
                                 &length, write, geth_dma_attrs(n));
    return length >= size && (tc4x_lmu_is_memory_window(mr) ||
           tc4x_cpu_ram_is_window(mr) ||
           (memory_region_is_ram(mr) && !memory_region_is_ram_device(mr) &&
            (!write || !mr->readonly)));
}

static bool geth_dma_read(unsigned n, uint32_t address, void *data, size_t size)
{
    return geth_dma_valid(n, address, size, false) &&
           dma_memory_read(&address_space_memory, address, data, size,
                           geth_dma_attrs(n)) == MEMTX_OK;
}

static bool geth_dma_write(unsigned n, uint32_t address, const void *data, size_t size)
{
    return geth_dma_valid(n, address, size, true) &&
           dma_memory_write(&address_space_memory, address, data, size,
                            geth_dma_attrs(n)) == MEMTX_OK;
}

static bool geth_read_desc(unsigned n, uint32_t address, uint32_t desc[4])
{
    if (!geth_dma_valid(n, address, 16, true) ||
        !geth_dma_read(n, address, desc, 16)) {
        return false;
    }
    /* The first multiword probe preserves the ordinary burst fault address.
     * Its metadata may overlap a CPU publication, so use only OWN from that
     * snapshot. Once OWN is seen set, the next DMA read barrier acquires the
     * published fields before they can enter the engine or prefetch cache. */
    if ((le32_to_cpu(desc[3]) & DESC_OWN) &&
        !geth_dma_read(n, address, desc, 16)) {
        return false;
    }
    for (unsigned i = 0; i < 4; i++) {
        desc[i] = le32_to_cpu(desc[i]);
    }
    return true;
}

static bool geth_ring_next(TC4xGethState *s, unsigned n, bool tx,
                           uint32_t current, uint32_t *next)
{
    uint32_t base = CH(s, n, tx ? 0x14 : 0x1c);
    uint32_t count = (CH(s, n, tx ? 0x30 : 0x34) & 0xffff) + 1;
    uint32_t stride = 16 + ((CH(s, n, 0) >> 18) & 7) * 8;
    uint64_t end = (uint64_t)base + count * stride;

    if (!base || end > (1ULL << 32) || current < base ||
        current >= end || (current - base) % stride) {
        return false;
    }
    *next = (uint64_t)current + stride == end ? base : current + stride;
    return true;
}

static uint64_t geth_ts_rollover(TC4xGethState *s)
{
    return REG(s, 0xd00) & BIT(9) ? 1000000000ULL : (1ULL << 31);
}

static bool geth_rx_prefetch(TC4xGethState *s, unsigned n,
                             TC4xGethRxState *rx, unsigned reserved)
{
    if (!geth_clocked(s) || !(CH(s, n, 8) & 1) ||
        timer_pending(s->reset_timer)) {
        return true;
    }
    /* Entries removed from the local cache during packet preflight still
     * belong to this DMA operation: OWN is returned only after the entire
     * packet, including its timestamp context, has been staged. Do not wrap
     * and cache those entries again before their writeback. */
    while (rx->count < TC4X_GETH_RX_CACHE &&
           rx->count + reserved < (CH(s, n, 0x34) & 0xffff) + 1 &&
           rx->fetch != CH(s, n, 0x2c)) {
        unsigned slot = (rx->head + rx->count) % TC4X_GETH_RX_CACHE;
        TC4xGethRxEntry *e = &rx->cache[slot];
        uint32_t next;
        if (!geth_ring_next(s, n, false, rx->fetch, &next) ||
            !geth_read_desc(n, rx->fetch, e->words)) {
            return false;
        }
        if (!(e->words[3] & DESC_OWN)) {
            break;
        }
        e->address = rx->fetch;
        rx->fetch = next;
        rx->count++;
    }
    return true;
}

static void geth_timestamp(TC4xGethState *s, uint64_t *seconds,
                           uint32_t *fraction)
{
    uint64_t elapsed = 0, rollover = geth_ts_rollover(s);

    if (geth_clocked(s) && (REG(s, 0xd00) & 1)) {
        int64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->ts_epoch;
        uint64_t ticks = clock_ns_to_ticks(s->fgeth, ns);
        if (REG(s, 0xd00) & BIT(1)) {
            uint64_t low, high;
            mulu64(&low, &high, ticks, s->ts_addend);
            ticks = (high << 32) | (low >> 32);
        }
        elapsed = muldiv64(ticks, (REG(s, 0xd04) >> 8) & 0xffff, 256);
    }
    elapsed += s->ts_fraction;
    *seconds = (s->ts_seconds + elapsed / rollover) & 0xffffffffffffULL;
    *fraction = elapsed % rollover;
}

static void geth_timestamp_commit(TC4xGethState *s)
{
    geth_timestamp(s, &s->ts_seconds, &s->ts_fraction);
    s->ts_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void geth_timestamp_command(TC4xGethState *s)
{
    uint32_t command = REG(s, 0xd00);
    uint64_t rollover = geth_ts_rollover(s);
    uint64_t sec = REG(s, 0xd10);
    uint64_t frac = REG(s, 0xd14) & 0x7fffffff;

    geth_timestamp_commit(s);
    if (command & BIT(2)) {
        s->ts_seconds = (REG(s, 0xd1c) & 0xffffULL) << 32 | sec;
        s->ts_seconds += frac / rollover;
        s->ts_fraction = frac % rollover;
    } else if (command & BIT(3)) {
        uint64_t higher = s->ts_seconds & 0xffff00000000ULL;
        if (REG(s, 0xd14) & BIT(31)) {
            /*
             * Seconds use two's complement; sub-seconds use rollover minus
             * the decrement. Account for the fractional borrow separately.
             */
            s->ts_seconds += (int32_t)sec - 1LL;
            if (!frac) {
                frac = rollover;
            }
        } else {
            s->ts_seconds += sec;
        }
        frac += s->ts_fraction;
        s->ts_seconds += frac / rollover;
        s->ts_fraction = frac % rollover;
        /* TSUPDT does not update the timestamp higher-word register. */
        s->ts_seconds = higher | (uint32_t)s->ts_seconds;
    }
    s->ts_seconds &= 0xffffffffffffULL;
    if (command & BIT(5)) {
        s->ts_addend = REG(s, 0xd18);
    }
    REG(s, 0xd00) &= ~TS_COMMANDS;
}

static bool geth_accept(TC4xGethState *s, const uint8_t *buf)
{
    uint32_t filter = REG(s, 8);
    static const uint8_t broadcast[6] = { 255, 255, 255, 255, 255, 255 };

    if (filter & (BIT(31) | BIT(0))) {
        return true;
    }
    if (!memcmp(buf, broadcast, 6)) {
        return !(filter & BIT(5));
    }
    if ((buf[0] & 1) && (filter & BIT(4))) {
        return true;
    }
    for (unsigned i = 0; i < 32; i++) {
        uint32_t high = REG(s, 0x300 + 8 * i);
        uint8_t address[6];
        if (i && !(high & BIT(31))) {
            continue;
        }
        stl_le_p(address, REG(s, 0x304 + 8 * i));
        stw_le_p(address + 4, high);
        if (!memcmp(buf, address, 6)) {
            return true;
        }
    }
    return false;
}

typedef struct GethRxDesc {
    uint32_t address, words[4];
    unsigned len[2];
} GethRxDesc;

#define RX_PACKET_TIMESTAMP BIT(0)
#define RX_PACKET_FCS BIT(1)

static int geth_rx_queue(TC4xGethState *s, const uint8_t *buf, size_t size)
{
    uint32_t queue_ctrl = REG(s, 0xa4), queue = queue_ctrl & 15;
    if ((lduw_be_p(buf + 12) == 0x8100 ||
         lduw_be_p(buf + 12) == 0x88a8) && size >= 18) {
        unsigned priority = buf[14] >> 5;
        for (unsigned q = 0; q < 8; q++) {
            if (REG(s, 0xa8 + (q / 4) * 4) &
                (1U << ((q % 4) * 8 + priority))) {
                queue = q;
                break;
            }
        }
    }
    if ((buf[0] & 1) && (queue_ctrl & BIT(15))) {
        queue = (queue_ctrl >> 8) & 15;
    }
    if (queue >= 8 || !((REG(s, 0xa0) >> (queue * 2)) & 3)) {
        return -1;
    }
    return queue;
}

static int geth_rx_channel(TC4xGethState *s, unsigned queue)
{
    uint32_t map = (REG(s, 0x1030 + (queue / 4) * 4) >> ((queue % 4) * 8)) & 0xff;
    if (!(REG(s, 0xe00c) & BIT(8 + (map & 7)))) {
        return -1;
    }
    unsigned n = (REG(s, 0xe014) >> (4 * (map & 7))) & 15;
    if (n >= TC4X_GETH_CHANNELS) {
        return -1;
    }
    return n;
}

static unsigned geth_rx_charge(unsigned length)
{
    /* FCS and word alignment occupy the queue even when stripped by DMA. */
    return ROUND_UP(MAX(length + 4, 64), 4);
}

static unsigned geth_rx_fifo_capacity(TC4xGethState *s, unsigned queue)
{
    return (((REG(s, 0x1140 + queue * 0x80) >> 16) & 0x7f) + 1) * 256;
}

/* Observe original backend bytes only, never read guest memory or classify
 * application protocols. Filtering precedes CRC/time calculation. All call
 * sites already own BQL; enabling tracing introduces no extra device locks. */
static void geth_rx_trace(TC4xGethState *s, const char *event,
                          const uint8_t *buf, size_t size, int q, int n,
                          uint32_t address, uint32_t status)
{
    static const uint8_t any_dst[6];
    uint32_t crc;
    int64_t host_ns;

    if (!trace_event_get_state_backends(TRACE_TC4X_GETH_RX_PACKET) &&
        !trace_event_get_state_backends(TRACE_TC4X_GETH_RX_STATE)) {
        return;
    }
    if ((s->rx_trace_length && s->rx_trace_length != size) ||
        (memcmp(s->rx_trace_dst.a, any_dst, sizeof(any_dst)) &&
         (size < 6 || memcmp(buf, s->rx_trace_dst.a, 6)))) {
        return;
    }
    crc = crc32(0, buf, size);
    host_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    trace_tc4x_geth_rx_packet(s, event, host_ns,
                            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), size, crc,
                            q, n, address, status);
    trace_tc4x_geth_rx_state(s, event, host_ns, crc,
                           q >= 0 ? s->rx_fifo[q].used : 0,
                           q >= 0 ? geth_rx_fifo_capacity(s, q) : 0,
                           q >= 0 ? s->rx_fifo[q].count : 0,
                           n >= 0 ? s->channel[n].rx.count : 0,
                           n >= 0 ? CH(s, n, 0x4c) : 0,
                           n >= 0 ? CH(s, n, 0x2c) : 0);
}

static void geth_rx_service_trace(TC4xGethState *s, const char *event, int q)
{
    if (!trace_event_get_state_backends(TRACE_TC4X_GETH_RX_SERVICE)) {
        return;
    }
    trace_tc4x_geth_rx_service(s, event,
                               qemu_clock_get_ns(QEMU_CLOCK_REALTIME),
                               qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), q,
                               s->rx_service_pending);
}

static void geth_rx_service_begin(TC4xGethState *s, unsigned q)
{
    bool first = !s->rx_service_pending;

    s->rx_service_pending |= BIT(q);
    if (first || !timer_pending(s->rx_resume_timer)) {
        timer_mod(s->rx_resume_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  RX_SERVICE_TIMEOUT_NS);
    }
    geth_rx_service_trace(s, "begin", q);
}

static bool geth_rx_service_ack(TC4xGethState *s, unsigned q)
{
    if (!(s->rx_service_pending & BIT(q))) {
        return false;
    }
    s->rx_service_pending &= ~BIT(q);
    geth_rx_service_trace(s, "ack", q);
    if (!s->rx_service_pending) {
        timer_mod(s->rx_resume_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  RX_SERVICE_RESUME_NS);
    }
    return true;
}

/* Return false only for a temporary lack of RX descriptors / stopped DMA. */
static bool geth_rx_transfer(TC4xGethState *s, unsigned q, unsigned n,
                             const uint8_t *buf, const TC4xGethRxPacket *p,
                             bool *raised)
{
    size_t size = p->length;
    uint32_t current, next, capacity, status, rx_control = CH(s, n, 8);
    uint8_t packet[TC4X_GETH_MAX_FRAME];
    unsigned used = 0, offset = 0, needed, count;
    bool timestamp = p->flags & RX_PACKET_TIMESTAMP;
    bool interrupt = false;
    g_autofree GethRxDesc *descs = NULL;
    TC4xGethRxState rx;

    *raised = false;

    if (!(rx_control & 1)) {
        geth_rx_trace(s, "stopped", buf, size, q, n, 0, rx_control);
        return false;
    }
    if ((CH(s, n, 0) & BIT(24)) || (CH(s, n, 0x34) & 0xfe0000)) {
        geth_rx_trace(s, "descriptor-format", buf, size, q, n, 0, DMA_DDE);
        geth_event(s, n, DMA_DDE | DMA_AIS);
        return true;
    }
    memcpy(packet, buf, size);
    needed = size;
    /* Backends carry Ethernet frames without FCS. */
    if (p->flags & RX_PACKET_FCS) {
        stl_le_p(packet + size, crc32(0, buf, size));
        needed += 4;
    }
    if (needed > 0x3fff) {
        geth_rx_trace(s, "dma-length", buf, size, q, n, 0, DMA_DDE);
        geth_event(s, n, DMA_DDE | DMA_AIS);
        return true;
    }
    capacity = ((rx_control >> 4) & 0x7ff) * 8;
    count = MIN((CH(s, n, 0x34) & 0xffff) + 1, 1024);
    descs = g_new0(GethRxDesc, count);
    current = CH(s, n, 0x4c);
    rx = s->channel[n].rx;
    /*
     * Preflight the entire packet, including a possible timestamp context.
     * Exhaustion does not overwrite CPU-owned buffers or part of a packet.
     */
    while (offset < needed || timestamp) {
        GethRxDesc *d;
        if (!geth_rx_prefetch(s, n, &rx, used)) {
            geth_rx_trace(s, "prefetch-error", buf, size, q, n,
                          current, DMA_FBE);
            geth_event(s, n, DMA_FBE | DMA_AIS);
            return true;
        }
        if (used == count || !rx.count) {
            geth_rx_trace(s, "no-descriptor", buf, size, q, n,
                          current, DMA_RBU);
            geth_event(s, n, DMA_RBU | DMA_AIS);
            return false;
        }
        d = &descs[used++];
        d->address = current;
        if (!geth_ring_next(s, n, false, current, &next) ||
            rx.cache[rx.head].address != current) {
            geth_rx_trace(s, "ring-error", buf, size, q, n,
                          current, DMA_FBE);
            geth_event(s, n, DMA_FBE | DMA_AIS);
            return true;
        }
        memcpy(d->words, rx.cache[rx.head].words, sizeof(d->words));
        rx.head = (rx.head + 1) % TC4X_GETH_RX_CACHE;
        rx.count--;
        current = next;
        if (offset == needed) {
            break;
        }
        for (unsigned b = 0; b < 2; b++) {
            if (d->words[b * 2] && offset < needed) {
                d->len[b] = MIN(capacity, needed - offset);
                if (!geth_dma_valid(n, d->words[b * 2], d->len[b], true)) {
                    geth_rx_trace(s, "buffer-error", buf, size, q, n,
                                  d->words[b * 2], DMA_FBE);
                    geth_event(s, n, DMA_FBE | DMA_AIS);
                    return true;
                }
                offset += d->len[b];
            }
        }
        if (!d->len[0] && !d->len[1]) {
            geth_rx_trace(s, "empty-buffer", buf, size, q, n,
                          d->address, DMA_DDE);
            geth_event(s, n, DMA_DDE | DMA_AIS);
            return true;
        }
    }
    offset = 0;
    for (unsigned i = 0; i < used; i++) {
        GethRxDesc *d = &descs[i];
        uint32_t wb[4] = { 0 };
        if (offset == needed) {
            wb[0] = cpu_to_le32(p->fraction);
            wb[1] = cpu_to_le32(p->seconds);
            wb[3] = cpu_to_le32(DESC_CTXT | BIT(4));
        } else {
            interrupt |= !!(d->words[3] & BIT(30));
            status = i == 0 ? DESC_FD : 0;
            for (unsigned b = 0; b < 2; b++) {
                if (d->len[b]) {
                    bool wrote = geth_dma_write(n, d->words[b * 2],
                                                 packet + offset, d->len[b]);
                    geth_rx_trace(s, wrote ? "data-written" : "data-write-error",
                                  buf, size, q, n, d->words[b * 2], d->len[b]);
                    CH(s, n, 0x5c) = d->words[b * 2] + d->len[b];
                    offset += d->len[b];
                }
            }
            if (offset == needed) {
                status |= DESC_LD | needed;
                if (timestamp) {
                    status |= BIT(27);
                }
                if (size >= 18 && lduw_be_p(buf + 12) == 0x8100) {
                    status |= 9U << 16; /* Single customer VLAN tag. */
                } else if (lduw_be_p(buf + 12) > 1500) {
                    status |= 7U << 16; /* Other Ethernet type packet. */
                }
            }
            wb[3] = cpu_to_le32(status);
        }
        bool wrote = geth_dma_write(n, d->address, wb, sizeof(wb));
        geth_rx_trace(s, wrote ? "descriptor-written" : "descriptor-write-error",
                      buf, size, q, n, d->address, le32_to_cpu(wb[3]));
    }
    CH(s, n, 0x4c) = current;
    s->channel[n].rx = rx;
    if (interrupt) {
        geth_event(s, n, DMA_RI | DMA_NIS);
    }
    *raised = interrupt;
    /* End of the attempt, not a claim that every earlier bus write succeeded. */
    geth_rx_trace(s, "dma-end", buf, size, q, n, current, interrupt);
    return true;
}

static void geth_rx_fifo_pop(TC4xGethRxFifo *f)
{
    unsigned charge = geth_rx_charge(f->packet[f->head].length);

    f->read = (f->read + charge) % TC4X_GETH_RX_FIFO_BYTES;
    f->used -= charge;
    f->head = (f->head + 1) % TC4X_GETH_RX_FIFO_PACKETS;
    f->count--;
}

static void geth_rx_fifo_copy(TC4xGethRxFifo *f, unsigned offset,
                              uint8_t *buf, unsigned size, bool write)
{
    unsigned first = MIN(size, TC4X_GETH_RX_FIFO_BYTES - offset);

    if (write) {
        memcpy(f->data + offset, buf, first);
        memcpy(f->data, buf + first, size - first);
    } else {
        memcpy(buf, f->data + offset, first);
        memcpy(buf + first, f->data, size - first);
    }
}

static void geth_rx_kick(TC4xGethState *s)
{
    for (unsigned q = 0; q < TC4X_GETH_CHANNELS; q++) {
        if (s->rx_fifo[q].count) {
            s->rx_pending |= BIT(q);
        }
    }
}

/* One packet per queue per event; no polling timer while DMA is suspended. */
/* Return false when the head encountered a stopped/suspended DMA,
 * even if RPF subsequently flushed that head. Pending work is separate. */
static bool geth_rx_step(TC4xGethState *s, unsigned q)
{
    TC4xGethRxFifo *f = &s->rx_fifo[q];
    uint8_t packet[TC4X_GETH_MAX_FRAME];
    int n = geth_rx_channel(s, q);
    bool transferred;
    bool raised;

    s->rx_pending &= ~BIT(q);
    if (!f->count) {
        return true;
    }
    if (n < 0 || !((REG(s, 0xa0) >> (q * 2)) & 3)) {
        return false;
    }
    geth_rx_fifo_copy(f, f->read, packet, f->packet[f->head].length, false);
    transferred = geth_rx_transfer(s, q, n, packet, &f->packet[f->head],
                                   &raised);
    if (!transferred && !(CH(s, n, 8) & BIT(31))) {
        return false;
    }
    geth_rx_trace(s, transferred ? "dequeue" : "rpf-flush", packet,
                  f->packet[f->head].length, q, n, 0, 0);
    geth_rx_fifo_pop(f);
    if (raised) {
        geth_rx_service_begin(s, q);
    }
    if (f->count) {
        s->rx_pending |= BIT(q);
    }
    return transferred;
}

static ssize_t geth_receive_internal(NetClientState *nc, const uint8_t *buf,
                                     size_t size, bool service_backpressure)
{
    TC4xGethState *s = qemu_get_nic_opaque(nc);
    TC4xGethRxPacket p = { 0 };
    TC4xGethRxFifo *f;
    unsigned charge, capacity, offset, slot;
    int q, n = -1;
    bool blocked = false;

    geth_rx_trace(s, "receive", buf, size, -1, -1, 0, 0);
    if (!geth_clocked(s) || geth_reset_pending(s) ||
        !(s->macen & 1) || !(REG(s, 4) & 1) ||
        size < 14 || size > TC4X_GETH_MAX_FRAME - 4 || !geth_accept(s, buf)) {
        geth_rx_trace(s, "filtered-or-disabled", buf, size, -1, -1, 0,
                      REG(s, 4));
        return size;
    }
    q = geth_rx_queue(s, buf, size);
    if (q < 0 || (n = geth_rx_channel(s, q)) < 0) {
        geth_rx_trace(s, "route-disabled", buf, size, q, n, 0, 0);
        return size;
    }
    if ((REG(s, 0x1030 + (q / 4) * 4) >> ((q % 4) * 8)) & BIT(4)) {
        geth_rx_trace(s, "route-mode", buf, size, q, n, 0, DMA_DDE);
        geth_event(s, n, DMA_DDE | DMA_AIS);
        return size;
    }
    /*
     * A completion interrupt being acknowledged does not mean the wire is
     * immediately ready again.  Preserve the RX service recovery interval
     * across successive host packets too.  Without this check a fast guest
     * acknowledgement lets QEMU flush an accumulated socket backlog back to
     * back, collapsing real inter-packet time and overrunning the guest's
     * bounded receive queue.
     */
    if (service_backpressure &&
        ((s->rx_service_pending & BIT(q)) ||
         (!s->rx_service_pending &&
          timer_pending(s->rx_resume_timer)))) {
        s->rx_backpressure = true;
        geth_rx_trace(s,
                      (s->rx_service_pending & BIT(q)) ?
                      "service-wait" : "resume-wait",
                      buf, size, q, n, 0, 0);
        return 0;
    }
    p.length = size;
    if ((REG(s, 0xd00) & 0x101) == 0x101) {
        p.flags |= RX_PACKET_TIMESTAMP;
        geth_timestamp(s, &p.seconds, &p.fraction);
    }
    if (!(REG(s, 4) & BIT(2)) &&
        !((REG(s, 4) & BIT(1)) && lduw_be_p(buf + 12) <= 1500)) {
        p.flags |= RX_PACKET_FCS;
    }
    f = &s->rx_fifo[q];
    capacity = geth_rx_fifo_capacity(s, q);
    charge = geth_rx_charge(size);
    /* Store-and-forward needs space for a complete frame before DMA starts. */
    if ((REG(s, 0x1140 + q * 0x80) & BIT(5)) && charge > capacity) {
        geth_rx_trace(s, "oversize", buf, size, q, n, 0, charge);
        return size;
    }
    if (f->count) {
        blocked = !geth_rx_step(s, q);
    }
    if (!f->count) {
        bool raised;
        if (geth_rx_transfer(s, q, n, buf, &p, &raised)) {
            if (raised) {
                geth_rx_service_begin(s, q);
            }
            return size;
        }
        blocked = true;
    }
    /* RPF is an explicit hardware policy: drop when RX DMA is suspended. */
    if (blocked && (CH(s, n, 8) & BIT(31))) {
        geth_rx_trace(s, "rpf-drop", buf, size, q, n, 0, charge);
        geth_schedule_dma(s);
        return size;
    }
    /* A frame larger than the MTL FIFO can never fit; do not stall forever. */
    if (charge > capacity) {
        geth_rx_trace(s, "oversize", buf, size, q, n, 0, charge);
        return size;
    }
    /* A nonempty FIFO is not itself a stopped/suspended DMA. Preserve a
     * new frame behind older frames when the head is making progress. */
    if (f->used > capacity - charge ||
        f->count == TC4X_GETH_RX_FIFO_PACKETS) {
        /*
         * The finite MTL FIFO cannot accept another frame now.  Real wire
         * traffic has no backpressure, but a QEMU backend (socket, tap, ...)
         * can deliver a host-side burst far denser than the modelled wire.
         * Returning zero parks this one frame in QEMU's incoming queue and
         * pauses backend reads until DMA makes room.  Keep the FIFO content
         * intact and resume the parked frame from geth_dma_done().
         */
        geth_rx_trace(s, "capacity-wait", buf, size, q, n, 0, charge);
        if (!service_backpressure) {
            return size;
        }
        s->rx_backpressure = true;
        geth_schedule_dma(s);
        return 0;
    }
    offset = (f->read + f->used) % TC4X_GETH_RX_FIFO_BYTES;
    slot = (f->head + f->count) % TC4X_GETH_RX_FIFO_PACKETS;
    f->packet[slot] = p;
    geth_rx_fifo_copy(f, offset, (uint8_t *)buf, size, true);
    f->count++;
    f->used += charge;
    geth_rx_trace(s, "queued", buf, size, q, n, 0, charge);
    /* A blocked head waits for an RX tail/control write, not a busy loop. */
    geth_schedule_dma(s);
    return size;
}

static ssize_t geth_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    return geth_receive_internal(nc, buf, size, true);
}

static bool geth_tx_checksum(TC4xGethChannel *c)
{
    unsigned mode = (c->tx_flags >> 16) & 3;
    uint8_t *p = c->tx_packet, *ip, *payload;
    unsigned offset = 14, ihl, length, protocol, checksum_offset;
    uint16_t type = lduw_be_p(p + 12), sum;
    uint32_t pseudo = 0;

    if (!mode) {
        return true;
    }
    for (unsigned tag = 0; tag < 2 && (type == 0x8100 || type == 0x88a8);
         tag++) {
        if (c->tx_len < offset + 4) {
            return false;
        }
        type = lduw_be_p(p + offset + 2);
        offset += 4;
    }
    ip = p + offset;
    if (type == 0x800) {
        if (c->tx_len < offset + 20 || (ip[0] >> 4) != 4) {
            return false;
        }
        ihl = (ip[0] & 15) * 4;
        length = lduw_be_p(ip + 2);
        if (ihl < 20 || length < ihl || c->tx_len < offset + length) {
            return false;
        }
        stw_be_p(ip + 10, 0);
        stw_be_p(ip + 10, net_raw_checksum(ip, ihl));
        if (mode == 1) {
            return true;
        }
        if (lduw_be_p(ip + 6) & 0x3fff) {
            return false; /* Fragmented offload is not supported. */
        }
        protocol = ip[9];
        length -= ihl;
        pseudo = net_checksum_add(8, ip + 12);
    } else if (type == 0x86dd) {
        if (c->tx_len < offset + 40 || (ip[0] >> 4) != 6) {
            return false;
        }
        ihl = 40;
        length = lduw_be_p(ip + 4);
        protocol = ip[6];
        if (c->tx_len < offset + ihl + length) {
            return false;
        }
        if (mode == 1) {
            return true;
        }
        pseudo = net_checksum_add(32, ip + 8);
    } else {
        return true; /* Non-IP frames are unaffected. */
    }
    payload = ip + ihl;
    switch (protocol) {
    case 6:
        if (length < 20 || (payload[12] >> 4) * 4 < 20 ||
            (payload[12] >> 4) * 4 > length) {
            return false;
        }
        checksum_offset = 16;
        break;
    case 17:
        if (length < 8 || lduw_be_p(payload + 4) != length) {
            return false;
        }
        checksum_offset = 6;
        break;
    case 1: case 2: case 58:
        if (length < 8) {
            return false;
        }
        checksum_offset = 2;
        break;
    default:
        return false;
    }
    if (mode == 3 || protocol == 1 || protocol == 2) {
        stw_be_p(payload + checksum_offset, 0);
    }
    pseudo = mode == 3 && protocol != 1 && protocol != 2 ?
             pseudo + protocol + length : 0;
    sum = net_checksum_finish(net_checksum_add(length, payload) + pseudo);
    stw_be_p(payload + checksum_offset, protocol == 17 && !sum ? 0xffff : sum);
    return true;
}

#define TC4X_GETH_TX_AUDIT_RING 64

typedef struct TC4xGethTxAudit {
    int64_t host_ns;
    int64_t virtual_ns;
    uint32_t desc;
    uint32_t next;
    uint32_t words[4];
    uint32_t lengths[2];
    uint32_t tx_len;
    uint32_t tx_flags;
    uint32_t crc;
    uint32_t payload_crc;
    uint32_t ip_src;
    uint32_t ip_dst;
    uint16_t udp_src;
    uint16_t udp_dst;
    uint8_t submessage;
    uint16_t declared;
    uint16_t actual;
    uint64_t sequence;
    char prefix[25];
    char writer[9];
    bool rtps_data;
    bool malformed;
} TC4xGethTxAudit;

static bool geth_tx_audit_enabled(void)
{
    static gsize initialized;
    static bool enabled;

    if (g_once_init_enter(&initialized)) {
        const char *option = getenv("TC4X_GETH_TX_AUDIT");
        enabled = option && !strcmp(option, "1");
        g_once_init_leave(&initialized, 1);
    }
    return enabled;
}

static void geth_tx_audit_parse(TC4xGethTxAudit *audit,
                                const uint8_t *packet, unsigned tx_len)
{
    const uint8_t *ip, *udp, *data;
    unsigned offset = 14, ihl, ip_len, udp_len, data_len, pos;

    memset(audit, 0, sizeof(*audit));
    audit->host_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    audit->virtual_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    audit->tx_len = tx_len;
    audit->crc = crc32(0, packet, tx_len);
    if (tx_len < 14) {
        return;
    }

    uint16_t type = lduw_be_p(packet + 12);
    for (unsigned tag = 0;
         tag < 2 && (type == 0x8100 || type == 0x88a8);
         tag++) {
        if (tx_len < offset + 4) {
            return;
        }
        type = lduw_be_p(packet + offset + 2);
        offset += 4;
    }
    if (type != 0x0800 || tx_len < offset + 28) {
        return;
    }

    ip = packet + offset;
    if ((ip[0] >> 4) != 4 || ip[9] != 17 ||
        (lduw_be_p(ip + 6) & 0x3fff)) {
        return;
    }
    ihl = (ip[0] & 15) * 4;
    ip_len = lduw_be_p(ip + 2);
    if (ihl < 20 || ip_len < ihl + 8 || offset + ip_len > tx_len) {
        return;
    }
    udp = ip + ihl;
    udp_len = lduw_be_p(udp + 4);
    if (udp_len < 9 || udp_len > ip_len - ihl) {
        return;
    }
    data = udp + 8;
    data_len = udp_len - 8;
    if (data_len < 20 || memcmp(data, "RTPS", 4)) {
        return;
    }

    audit->ip_src = ldl_be_p(ip + 12);
    audit->ip_dst = ldl_be_p(ip + 16);
    audit->udp_src = lduw_be_p(udp);
    audit->udp_dst = lduw_be_p(udp + 2);
    for (unsigned i = 0; i < 12; i++) {
        sprintf(audit->prefix + i * 2, "%02x", data[8 + i]);
    }

    pos = 20;
    while (pos + 4 <= data_len) {
        uint8_t submessage = data[pos];
        uint8_t flags = data[pos + 1];
        bool little = flags & 1;
        uint16_t declared = little ?
            lduw_le_p(data + pos + 2) : lduw_be_p(data + pos + 2);
        unsigned remaining = data_len - pos - 4;
        unsigned end = declared ? pos + 4 + declared : data_len;

        if (declared > remaining) {
            audit->malformed = true;
            audit->submessage = submessage;
            audit->declared = declared;
            audit->actual = remaining;
        }
        if (submessage == 0x15 && remaining >= 20) {
            const uint8_t *body = data + pos + 4;
            int64_t hi = little ? ldl_le_p(body + 12) : ldl_be_p(body + 12);
            uint32_t lo = little ? ldl_le_p(body + 16) : ldl_be_p(body + 16);
            unsigned body_len = MIN(remaining, (unsigned)declared);

            audit->rtps_data = true;
            audit->writer[0] = '\0';
            for (unsigned i = 0; i < 4; i++) {
                sprintf(audit->writer + i * 2, "%02x", body[8 + i]);
            }
            audit->sequence = ((uint64_t)(uint32_t)hi << 32) | lo;
            audit->submessage = submessage;
            audit->declared = declared;
            audit->actual = body_len;
            audit->payload_crc = body_len > 20 ?
                crc32(0, body + 20, body_len - 20) : 0;
            return;
        }
        if (audit->malformed || end > data_len || !declared) {
            return;
        }
        pos = end;
    }
}

static bool geth_tx_audit_same_sample(const TC4xGethTxAudit *left,
                                      const TC4xGethTxAudit *right)
{
    return left->rtps_data && right->rtps_data &&
        !strcmp(left->prefix, right->prefix) &&
        !strcmp(left->writer, right->writer) &&
        left->sequence == right->sequence;
}

static void geth_tx_audit_publish(unsigned n, uint32_t current, uint32_t next,
                                  const uint32_t words[4],
                                  const unsigned lengths[2],
                                  TC4xGethChannel *c)
{
    static TC4xGethTxAudit ring[TC4X_GETH_TX_AUDIT_RING];
    static unsigned head;
    static unsigned count;
    TC4xGethTxAudit audit;
    const TC4xGethTxAudit *match = NULL;

    if (!geth_tx_audit_enabled()) {
        return;
    }

    geth_tx_audit_parse(&audit, c->tx_packet, c->tx_len);
    audit.desc = current;
    audit.next = next;
    memcpy(audit.words, words, sizeof(audit.words));
    audit.lengths[0] = lengths[0];
    audit.lengths[1] = lengths[1];
    audit.tx_flags = c->tx_flags;

    if (audit.rtps_data) {
        unsigned available = MIN(count, TC4X_GETH_TX_AUDIT_RING);
        for (unsigned i = 1; i <= available; i++) {
            const TC4xGethTxAudit *old =
                &ring[(head + TC4X_GETH_TX_AUDIT_RING - i) %
                      TC4X_GETH_TX_AUDIT_RING];
            if (geth_tx_audit_same_sample(old, &audit)) {
                match = old;
                break;
            }
        }
    }

    if (audit.malformed ||
        (match && match->payload_crc != audit.payload_crc)) {
        const char *event = audit.malformed ? "malformed" :
                            "payload-mismatch";
        const char *match_kind = !match ? "none" :
            audit.tx_len != match->tx_len ? "length-mismatch" :
                                           "content-mismatch";
        fprintf(stderr,
                "GETHTXAUDIT event=%s match=%s "
                "host_ns=%" PRId64 " virtual_ns=%" PRId64
                " channel=%u desc=%08x next=%08x"
                " words=%08x,%08x,%08x,%08x"
                " lengths=%x,%x txlen=%x txflags=%08x crc=%08x"
                " payload_crc=%08x"
                " ip=%08x>%08x udp=%u>%u prefix=%s writer=%s"
                " sequence=%" PRIu64 " submessage=%u declared=%u actual=%u"
                " match_desc=%08x match_next=%08x"
                " match_words=%08x,%08x,%08x,%08x"
                " match_lengths=%x,%x match_txlen=%x"
                " match_crc=%08x match_payload_crc=%08x"
                " match_delta_us=%" PRId64 "\n",
                event, match_kind,
                audit.host_ns, audit.virtual_ns, n, audit.desc, audit.next,
                audit.words[0], audit.words[1], audit.words[2], audit.words[3],
                audit.lengths[0], audit.lengths[1], audit.tx_len,
                audit.tx_flags, audit.crc, audit.payload_crc,
                audit.ip_src, audit.ip_dst,
                audit.udp_src, audit.udp_dst, audit.prefix, audit.writer,
                audit.sequence, audit.submessage, audit.declared,
                audit.actual,
                match ? match->desc : 0, match ? match->next : 0,
                match ? match->words[0] : 0, match ? match->words[1] : 0,
                match ? match->words[2] : 0, match ? match->words[3] : 0,
                match ? match->lengths[0] : 0,
                match ? match->lengths[1] : 0,
                match ? match->tx_len : 0, match ? match->crc : 0,
                match ? match->payload_crc : 0,
                match ? (audit.host_ns - match->host_ns) / 1000 : 0);
    }

    ring[head] = audit;
    head = (head + 1) % TC4X_GETH_TX_AUDIT_RING;
    count = MIN(count + 1, TC4X_GETH_TX_AUDIT_RING);
}

static void geth_tx_step(TC4xGethState *s, unsigned n)
{
    TC4xGethChannel *c = &s->channel[n];
    uint32_t current = CH(s, n, 0x44), next, d[4], wb, events = 0;
    unsigned lengths[2];
    bool error = false;

    if (!(CH(s, n, 4) & 1) || !(s->macen & 1) || !(REG(s, 0) & 1) ||
        !geth_tx_connected(s, n)) {
        return;
    }
    s->tx_pending &= ~(1U << n);
    if (current == CH(s, n, 0x24)) {
        return;
    }
    if ((CH(s, n, 4) & BIT(28)) ||
        !geth_ring_next(s, n, true, current, &next) ||
        !geth_read_desc(n, current, d)) {
        geth_event(s, n, DMA_FBE | DMA_AIS);
        return;
    }
    if (!(d[3] & DESC_OWN)) {
        geth_event(s, n, DMA_TBU | DMA_AIS);
        return;
    }
    if (d[3] & DESC_CTXT) {
        /*
         * Empty/PID-only contexts are used even for ordinary MCAL packets.
         * VLAN insertion and one-step timestamp modification are unsupported.
         */
        error = c->tx_active ||
                (d[3] & (BIT(16) | BIT(17) | BIT(26) | BIT(27)));
        wb = (d[3] & ~DESC_OWN) | (error ? BIT(29) : 0);
        if (error) {
            events |= DMA_CDE | DMA_AIS;
        }
    } else {
        lengths[0] = d[2] & 0x3fff;
        lengths[1] = (d[2] >> 16) & 0x3fff;
        if (d[3] & DESC_FD) {
            error = c->tx_active;
            c->tx_active = true;
            c->tx_len = 0;
            c->tx_flags = d[3];
        }
        error |= !c->tx_active || (d[2] & (3U << 14)) ||
                 (d[2] & BIT(30)) ||
                 (d[3] & (7U << 23)) || (REG(s, 0) & (7U << 20)) ||
                 c->tx_len + lengths[0] + lengths[1] > TC4X_GETH_MAX_FRAME;
        for (unsigned b = 0; b < 2 && !error; b++) {
            if (lengths[b]) {
                if (!geth_dma_read(n, d[b], c->tx_packet + c->tx_len,
                                   lengths[b])) {
                    geth_event(s, n, DMA_FBE | DMA_AIS);
                    return;
                }
                CH(s, n, 0x54) = d[b] + lengths[b];
                c->tx_len += lengths[b];
            }
        }
        if ((d[3] & DESC_LD) && !error) {
            unsigned crc_control = (c->tx_flags >> 26) & 3;
            error = c->tx_len < 14 ||
                    c->tx_len != (c->tx_flags & 0x7fff) ||
                    (crc_control >= 2 && c->tx_len < 18);
            if (!error) {
                error = !geth_tx_checksum(c);
            }
            if (!error) {
                if (crc_control >= 2) {
                    c->tx_len -= 4;
                } else if (!crc_control && c->tx_len < 60) {
                    memset(c->tx_packet + c->tx_len, 0, 60 - c->tx_len);
                    c->tx_len = 60;
                }
                geth_tx_audit_publish(n, current, next, d, lengths, c);
                if (REG(s, 4) & BIT(10)) {
                    geth_receive_internal(qemu_get_queue(s->nic),
                                          c->tx_packet, c->tx_len, false);
                } else {
                    qemu_send_packet(qemu_get_queue(s->nic),
                                     c->tx_packet, c->tx_len);
                }
            }
        }
        /* Normal TX writeback changes only TDES3[31:24]. */
        wb = d[3] & (0x00ffffff | DESC_FD | DESC_LD);
        if (error) {
            wb |= BIT(27);
            events |= DMA_DDE | DMA_AIS;
        } else if (d[2] & BIT(31)) {
            events |= DMA_TI | DMA_NIS;
        }
        if (error || (d[3] & DESC_LD)) {
            c->tx_active = false;
            c->tx_len = 0;
        }
    }
    wb = cpu_to_le32(wb);
    if (!geth_dma_write(n, current + 12, &wb, sizeof(wb))) {
        geth_event(s, n, DMA_FBE | DMA_AIS);
        return;
    }
    CH(s, n, 0x44) = next;
    if (next != CH(s, n, 0x24) && !error) {
        s->tx_pending |= 1U << n;
    }
    /* The vCPU may run concurrently: publish descriptor ownership before
     * reporting its completion. Failed writeback reports FBE only. */
    if (events) {
        geth_event(s, n, events);
    }
}

static void geth_schedule_dma_from(TC4xGethState *s, int64_t origin,
                                   bool continuing);

static void geth_rx_resume_timer_cb(void *opaque)
{
    TC4xGethState *s = opaque;

    if (s->rx_service_pending) {
        /*
         * A conforming guest acknowledges a completion interrupt by writing
         * RX tail or the status W1C before this deadline. Keep a malformed or
         * stopped guest from silently disabling the host network backend
         * forever, while retaining the hardware-capacity checks on delivery.
         */
        geth_rx_service_trace(s, "timeout", -1);
        s->rx_service_pending = 0;
    }
    s->rx_backpressure = false;
    qemu_flush_queued_packets(qemu_get_queue(s->nic));
}

static void geth_rx_resume_backend(TC4xGethState *s)
{
    if (!s->rx_backpressure || s->rx_service_pending ||
        timer_pending(s->rx_resume_timer)) {
        return;
    }
    s->rx_backpressure = false;
    qemu_flush_queued_packets(qemu_get_queue(s->nic));
}

static void geth_dma_done(void *opaque)
{
    TC4xGethState *s = opaque;
    /* QEMU removes the timer before entering its callback. Preserve the
     * scheduled device deadline separately, rather than using late host
     * callback entry as the beginning of the next hardware operation. */
    int64_t completed = s->dma_deadline;

    if (!geth_clocked(s) || geth_reset_pending(s)) {
        s->dma_deadline = 0;
        return;
    }
    if (REG(s, 0xd00) & TS_COMMANDS) {
        geth_timestamp_command(s);
    }
    for (unsigned n = 0; n < TC4X_GETH_CHANNELS; n++) {
        if (s->tx_pending & (1U << n)) {
            geth_tx_step(s, n);
        }
    }
    if ((s->macen & 1) && (REG(s, 4) & 1)) {
        for (unsigned q = 0; q < TC4X_GETH_CHANNELS; q++) {
            if (s->rx_pending & BIT(q)) {
                geth_rx_step(s, q);
            }
        }
    }
    geth_schedule_dma_from(s, completed, true);
    geth_rx_resume_backend(s);
}

static void geth_schedule_dma_from(TC4xGethState *s, int64_t origin,
                                   bool continuing)
{
    bool pending = (REG(s, 0xd00) & TS_COMMANDS) ||
                   (s->rx_pending && (s->macen & 1) && (REG(s, 4) & 1));
    if ((s->macen & 1) && (REG(s, 0) & 1)) {
        for (unsigned n = 0; n < TC4X_GETH_CHANNELS; n++) {
            pending |= (s->tx_pending & (1U << n)) && (CH(s, n, 4) & 1) &&
                       geth_tx_connected(s, n);
        }
    }
    if (!geth_clocked(s) || geth_reset_pending(s) || !pending) {
        timer_del(s->dma_timer);
        s->dma_deadline = 0;
    } else if (continuing || !timer_pending(s->dma_timer)) {
        int64_t delay = MAX(1, clock_ticks_to_ns(s->fgeth, 4));

        s->dma_deadline = origin > INT64_MAX - delay ?
                          INT64_MAX : origin + delay;
        timer_mod(s->dma_timer, s->dma_deadline);
    }
}

static void geth_schedule_dma(TC4xGethState *s)
{
    /* A newly kicked/clocked operation starts now. A pending operation is
     * never postponed by an unrelated MMIO or RX arrival. */
    geth_schedule_dma_from(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), false);
}

static void geth_core_reset(TC4xGethState *s)
{
    geth_reset_trace(s, "core-reset", 0, 0);
    timer_del(s->dma_timer);
    timer_del(s->rx_resume_timer);
    s->tx_pending = s->rx_pending = 0;
    s->rx_backpressure = false;
    s->rx_service_pending = 0;
    memset(s->rx_fifo, 0, sizeof(s->rx_fifo));
    s->ts_seconds = s->ts_fraction = s->ts_addend = 0;
    s->ts_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    memset(s->channel, 0, sizeof(s->channel));
    memset(s->core, 0, sizeof(s->core));
    for (unsigned p = 0; p < 2; p++) {
        geth_mdio_reset(&s->mdio[p]);
    }
    REG(s, 0x300) = lduw_le_p(s->conf.macaddr.a + 4);
    REG(s, 0x304) = ldl_le_p(s->conf.macaddr.a);
    geth_update_irq(s);
}

static bool geth_reset_pending(TC4xGethState *s)
{
    return (s->rst[0] & s->rst[1] & 1) ||
           (s->core[DMA_MODE] & 1);
}

static void geth_schedule_reset(TC4xGethState *s)
{
    if ((s->clc & 2) || !clock_get(s->fgeth) || !geth_reset_pending(s)) {
        timer_del(s->reset_timer);
    } else if (!timer_pending(s->reset_timer)) {
        /* Functional reset latency, not a calibrated silicon reset duration. */
        timer_mod(s->reset_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  MAX(1, clock_ticks_to_ns(s->fgeth, 4)));
    }
}

static void geth_reset_done(void *opaque)
{
    TC4xGethState *s = opaque;
    geth_reset_trace(s, "reset-callback", 0, 0);
    if ((s->clc & 2) || !clock_get(s->fgeth)) {
        return;
    }
    if (s->rst[0] & s->rst[1] & 1) {
        s->rst[0] &= ~1u;
        s->rst[1] &= ~1u;
        s->rst[2] |= 1;
    }
    geth_core_reset(s);
}

static uint32_t geth_core_mask(hwaddr offset)
{
    if (offset >= 0x1f100 && offset < 0x1f500) {
        switch (offset & 0x7f) {
        case 0x00: return 0x011d0000;
        case 0x04: return 0x7f3f0001;
        case 0x08: return 0x8f3f7ff1;
        case 0x14: case 0x1c: case 0x24: case 0x2c: return 0xfffffff8;
        case 0x30: return 0x0100ffff;
        case 0x34: return 0x01feffff;
        case 0x38: return 0xf3c7;
        case 0x3c: return 0x83ff30ff;
        case 0x60: return 0xf3c7;
        default: return 0;
        }
    }
    if (offset >= 0x10000 && offset < 0x14000) {
        hwaddr port_offset = offset & 0x1fff;
        if (port_offset >= 0x300 && port_offset < 0x400) {
            return port_offset & 4 ? UINT32_MAX : 0xc00fffff;
        }
        if (port_offset >= 0x1100 && port_offset < 0x1500) {
            switch (port_offset & 0x7f) {
            case 0: return 0x007f077f; /* TX queue enable/threshold/size */
            case 0x10: return 3; /* ETS configuration */
            case 0x18: return 0x001fffff; /* Quantum weight */
            case 0x40: return 0x007f00fb; /* RX queue operation mode */
            case 0x4c: return 15; /* RX arbitration */
            case 0x50: return 0x007e007e; /* RX queue flow control */
            default: return 0;
            }
        }
        switch (port_offset) {
        case 0: return 0xe0713ffb;
        case 4: return 0x3fff7fff;
        case 8: return 0x80311bf9;
        case 0xc: return 0x0f0f;
        case 0x70: return 0xffff00f3;
        case 0x90: return 3;
        case 0xa0: return 0xffff;
        case 0xa4: return 0xfff08fff;
        case 0xa8: case 0xac: return UINT32_MAX;
        case 0xb4: return 0xf031;
        case 0xb8: return 0xffff;
        case 0xd00: return 0x111fff6f;
        case 0xd04: return 0x00ffff00;
        case 0xd10: case 0xd14: case 0xd18: return UINT32_MAX;
        case 0xd1c: return 0xffff;
        case 0x1000: return 0x00008064;
        case 0x1030: case 0x1034: return 0x17171717;
        case 0x10c8: return 0x1111;
        default: return 0;
        }
    }
    switch (offset) {
    case 0x1e00c: case 0x1e018: return 0xff00ffff; /* Bridge port enables */
    case 0x1e010: case 0x1e01c: /* Bridge TX queue to DMA channel */
    case 0x1e014: case 0x1e020: return UINT32_MAX; /* Bridge RX to DMA */
    case 0x100b4: case 0x120b4: return 0xf031; /* MAC interrupt enables */
    case 0x110c8: case 0x130c8: return 0x1111; /* MTL ECC enables */
    case 0x1f000: return 0x3131; /* DMA mode */
    case 0x1f004: return 0x1f1ff4ff; /* DMA system bus mode */
    case 0x1f068: return 2; /* DMA ECC enable */
    default: return 0;
    }
}

/* Bring an already due DMA event into view before a channel access.
 * Device callbacks and vCPU MMIO share the BQL. This uses the ordinary
 * timer dispatcher, never advances virtual time and never fires a future
 * event. The main loop remains responsible without CPU GETH accesses. */
static void geth_sync_dma(TC4xGethState *s)
{
    if (geth_clocked(s) && !geth_reset_pending(s) &&
        timer_pending(s->dma_timer) &&
        timer_expire_time_ns(s->dma_timer) <=
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) {
        /* Keep the normal disabled-clock/replay checks and the ordering
         * of every earlier expired event on this same timer list. */
        timerlist_run_timers(s->dma_timer->timer_list);
    }
}

static uint64_t geth_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xGethState *s = opaque;
    if (offset >= 0x1f100 && offset < 0x1f500) {
        geth_sync_dma(s);
    }
    if (geth_mdio_reg(offset)) {
        return geth_mdio_read(s, offset, size);
    }
    if (offset == 0x10d08 || offset == 0x10d0c || offset == 0x10d1c) {
        uint64_t seconds;
        uint32_t fraction;
        geth_timestamp(s, &seconds, &fraction);
        return offset == 0x10d08 ? (uint32_t)seconds :
               offset == 0x10d0c ? fraction : seconds >> 32;
    }
    if (offset == 0x1f008 ||
        (offset >= 0x1f100 && offset < 0x1f500 &&
         ((offset & 0x7f) == 0x44 || (offset & 0x7f) == 0x4c ||
          (offset & 0x7f) == 0x54 || (offset & 0x7f) == 0x5c ||
          (offset & 0x7f) == 0x64))) {
        return REG(s, offset - 0x10000);
    }
    if (offset >= 0x40 && offset < 0x198 && (offset & 0x1f) < 0x18) {
        return s->accen[(offset - 0x40) / 4];
    }
    if (geth_core_mask(offset)) {
        return s->core[(offset - 0x10000) / 4];
    }
    switch (offset) {
    case 0: return s->clc;
    case 0xc: case 0x10: case 0x14: return s->rst[(offset - 0xc) / 4];
    case 0x18: return s->macen;
    case 0x24: return s->protse;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-geth: read offset 0x%" HWADDR_PRIx
                      " not implemented\n", offset);
        return 0;
    }
}

static void geth_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    TC4xGethState *s = opaque;
    uint32_t mask = geth_core_mask(offset);

    if (offset >= 0x1f100 && offset < 0x1f500) {
        geth_sync_dma(s);
    }
    /* Capture DMA configuration/start boundaries as well as MAC and reset.
     * Ring-tail writes occur for every packet and deliberately stay out of
     * this bounded startup trace, as do status/W1C writes. Snapshot fields
     * above describe the state before this transaction. No guest state is
     * read through the bus. */
    bool dma_start_config = offset >= 0x1f100 && offset < 0x1f500 &&
        ((offset & 0x7f) == 0 || (offset & 0x7f) == 4 ||
         (offset & 0x7f) == 8 || (offset & 0x7f) == 0x14 ||
         (offset & 0x7f) == 0x1c || (offset & 0x7f) == 0x30 ||
         (offset & 0x7f) == 0x34 || (offset & 0x7f) == 0x38);
    bool bridge_config = offset >= 0x1e00c && offset <= 0x1e020;
    bool tx_queue_config = offset >= 0x11100 && offset < 0x11500 &&
                           !(offset & 0x7f);
    /* The three control/MAC APU banks are written only during setup.
     * Observe their ordering without enforcing or changing permissions. */
    bool apu_config = offset >= 0x40 && offset < 0xa0 &&
                      (offset & 0x1f) < 0x18;
    if (offset == 0 || offset == 0xc || offset == 0x10 || offset == 0x18 ||
        offset == 0x1f000 || offset == 0x1f004 ||
        offset == 0x10000 || dma_start_config || bridge_config ||
        tx_queue_config || apu_config) {
        geth_reset_trace(s, "guest-write", offset, value);
    }
    if (geth_mdio_reg(offset)) {
        geth_mdio_write(s, offset, value, size);
        return;
    }
    if (offset == 0 || offset == 0x18 || offset == 0xc ||
        offset == 0x10 || offset == 0x1f000) {
        for (unsigned p = 0; p < 2; p++) {
            geth_mdio_stop(&s->mdio[p]);
        }
    }
    if (offset >= 0x40 && offset < 0x198 && (offset & 0x1f) < 0x18) {
        static const uint32_t masks[] = {
            UINT32_MAX, 0xff, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
        };
        s->accen[(offset - 0x40) / 4] = value & masks[(offset & 0x1f) / 4];
        return;
    }
    if (mask) {
        uint32_t old = REG(s, offset - 0x10000);
        if (offset == 0x10d00 || offset == 0x10d04 || offset == 0x10d1c) {
            geth_timestamp_commit(s);
        }
        REG(s, offset - 0x10000) = value & mask;
        if (offset == 0x10d00) {
            REG(s, 0xd00) |= old & TS_COMMANDS;
        } else if (offset == 0x10d1c) {
            s->ts_seconds = (s->ts_seconds & UINT32_MAX) |
                            ((value & 0xffff) << 32);
        } else if (offset >= 0x1f100 && offset < 0x1f500) {
            unsigned n = (offset - 0x1f100) / 0x80;
            switch (offset & 0x7f) {
            case 0x14:
                CH(s, n, 0x44) = value & mask;
                break;
            case 0x1c:
                CH(s, n, 0x4c) = value & mask;
                memset(&s->channel[n].rx, 0, sizeof(s->channel[n].rx));
                s->channel[n].rx.fetch = value & mask;
                break;
            case 0x04: case 0x24:
                s->tx_pending |= 1U << n;
                break;
            case 0x2c:
                geth_rx_service_ack(s, n);
                break;
            case 0x60:
                CH(s, n, 0x60) = old & ~(value & mask);
                geth_rx_service_ack(s, n);
                break;
            }
            if ((offset & 0x7f) == 8 || (offset & 0x7f) == 0x2c ||
                (offset & 0x7f) == 0x1c) {
                geth_rx_kick(s);
            }
            if (((offset & 0x7f) == 8 || (offset & 0x7f) == 0x2c) &&
                !geth_rx_prefetch(s, n, &s->channel[n].rx, 0)) {
                geth_event(s, n, DMA_FBE | DMA_AIS);
            }
        }
        if (offset == 0x10004 || offset == 0x100a0 ||
            offset == 0x11030 || offset == 0x11034 ||
            offset == 0x1e00c || offset == 0x1e014) {
            geth_rx_kick(s);
        }
        geth_update_irq(s);
        geth_schedule_reset(s);
        geth_schedule_dma(s);
        for (unsigned p = 0; p < 2; p++) {
            geth_mdio_schedule(&s->mdio[p]);
        }
        return;
    }
    switch (offset) {
    case 0:
        geth_timestamp_commit(s);
        s->clc = (value & 9) | ((value & 1) << 1);
        break;
    case 0xc:
        s->rst[0] = (s->rst[0] & 1) | (value & 0xf01);
        break;
    case 0x10:
        s->rst[1] |= value & 1;
        if (value & (1U << 31)) {
            s->rst[2] = 0;
        }
        break;
    case 0x14:
        return;
    case 0x18:
        s->macen = value & 3;
        break;
    case 0x24:
        if (value & 8) {
            s->protse = (s->protse & ~7U) | (value & 7);
        }
        if (value & (1U << 31)) {
            s->protse = (s->protse & 7) | (value & 0x7fff0000);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-geth: write offset 0x%" HWADDR_PRIx
                      " value 0x%" PRIx64 " not implemented\n", offset, value);
        return;
    }
    geth_rx_kick(s);
    geth_schedule_reset(s);
    geth_schedule_dma(s);
    for (unsigned p = 0; p < 2; p++) {
        geth_mdio_schedule(&s->mdio[p]);
    }
}

static bool geth_accepts(void *opaque, hwaddr offset, unsigned size,
                         bool is_write, MemTxAttrs attrs)
{
    return size == 4 || geth_mdio_reg(offset);
}

static const MemoryRegionOps geth_ops = {
    .read = geth_read, .write = geth_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4,
               .unaligned = false, .accepts = geth_accepts },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void geth_clock_changed(void *opaque, ClockEvent event)
{
    TC4xGethState *s = opaque;
    if (event == ClockPreUpdate) {
        geth_timestamp_commit(s);
        for (unsigned p = 0; p < 2; p++) {
            geth_mdio_stop(&s->mdio[p]);
        }
        return;
    }
    timer_del(s->reset_timer);
    timer_del(s->dma_timer);
    geth_rx_kick(s);
    geth_schedule_reset(s);
    geth_schedule_dma(s);
    for (unsigned p = 0; p < 2; p++) {
        geth_mdio_schedule(&s->mdio[p]);
    }
}

static void geth_reset(DeviceState *dev)
{
    TC4xGethState *s = TC4X_GETH(dev);
    timer_del(s->reset_timer);
    s->clc = 3;
    s->macen = s->protse = 0;
    memset(s->rst, 0, sizeof(s->rst));
    memset(s->accen, 0, sizeof(s->accen));
    geth_core_reset(s);
}

static NetClientInfo geth_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = geth_receive,
};

static void geth_realize(DeviceState *dev, Error **errp)
{
    TC4xGethState *s = TC4X_GETH(dev);
    if (!memory_region_init_ram(&s->ram, OBJECT(s), "tc4x-geth.ram",
                                 0x10000, errp)) {
        return;
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->ram);
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&geth_net_info, &s->conf,
                         object_get_typename(OBJECT(dev)), dev->id,
                         &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static void geth_unrealize(DeviceState *dev)
{
    TC4xGethState *s = TC4X_GETH(dev);
    timer_del(s->reset_timer);
    timer_del(s->dma_timer);
    timer_del(s->rx_resume_timer);
    for (unsigned p = 0; p < 2; p++) {
        timer_del(s->mdio[p].timer);
    }
    qemu_del_nic(s->nic);
}

static void geth_init(Object *obj)
{
    TC4xGethState *s = TC4X_GETH(obj);
    for (unsigned p = 0; p < 2; p++) {
        s->mdio[p].owner = s;
        s->mdio[p].port = p;
        s->mdio[p].input = true;
        s->mdio[p].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, geth_mdio_timer,
                                       &s->mdio[p]);
    }
    qdev_init_gpio_in_named(DEVICE(s), geth_mdio_input, "mdio-in", 2);
    qdev_init_gpio_out_named(DEVICE(s), s->mdio_pins, "mdio", 6);
    s->reset_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, geth_reset_done, s);
    s->dma_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, geth_dma_done, s);
    s->rx_resume_timer =
        timer_new_ns(QEMU_CLOCK_VIRTUAL, geth_rx_resume_timer_cb, s);
    s->fgeth = qdev_init_clock_in(DEVICE(s), "fgeth", geth_clock_changed, s,
                                ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &geth_ops, s, TYPE_TC4X_GETH, 0x20000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (unsigned n = 0; n < ARRAY_SIZE(s->irq); n++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[n]);
    }
}

static void geth_finalize(Object *obj)
{
    timer_free(TC4X_GETH(obj)->reset_timer);
    timer_free(TC4X_GETH(obj)->dma_timer);
    timer_free(TC4X_GETH(obj)->rx_resume_timer);
    for (unsigned p = 0; p < 2; p++) {
        timer_free(TC4X_GETH(obj)->mdio[p].timer);
    }
}

static const VMStateDescription vmstate_geth_rx_entry = {
    .name = TYPE_TC4X_GETH "/rx-entry", .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(address, TC4xGethRxEntry),
        VMSTATE_UINT32_ARRAY(words, TC4xGethRxEntry, 4),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_geth_rx = {
    .name = TYPE_TC4X_GETH "/rx", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(fetch, TC4xGethRxState),
        VMSTATE_UINT8(head, TC4xGethRxState),
        VMSTATE_UINT8(count, TC4xGethRxState),
        VMSTATE_STRUCT_ARRAY(cache, TC4xGethRxState, TC4X_GETH_RX_CACHE,
                             1, vmstate_geth_rx_entry, TC4xGethRxEntry),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_geth_channel = {
    .name = TYPE_TC4X_GETH "/channel", .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(tx_len, TC4xGethChannel),
        VMSTATE_UINT32(tx_flags, TC4xGethChannel),
        VMSTATE_BOOL(tx_active, TC4xGethChannel),
        VMSTATE_BUFFER(tx_packet, TC4xGethChannel),
        VMSTATE_STRUCT(rx, TC4xGethChannel, 1, vmstate_geth_rx,
                       TC4xGethRxState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_geth_rx_packet = {
    .name = TYPE_TC4X_GETH "/rx-packet", .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(seconds, TC4xGethRxPacket),
        VMSTATE_UINT32(fraction, TC4xGethRxPacket),
        VMSTATE_UINT16(length, TC4xGethRxPacket),
        VMSTATE_UINT8(flags, TC4xGethRxPacket),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_geth_rx_fifo = {
    .name = TYPE_TC4X_GETH "/rx-fifo", .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(read, TC4xGethRxFifo),
        VMSTATE_UINT32(used, TC4xGethRxFifo),
        VMSTATE_UINT16(head, TC4xGethRxFifo),
        VMSTATE_UINT16(count, TC4xGethRxFifo),
        VMSTATE_STRUCT_ARRAY(packet, TC4xGethRxFifo, TC4X_GETH_RX_FIFO_PACKETS,
                             1, vmstate_geth_rx_packet, TC4xGethRxPacket),
        VMSTATE_BUFFER(data, TC4xGethRxFifo),
        VMSTATE_END_OF_LIST()
    },
};

static bool geth_rx_fifos_needed(void *opaque)
{
    TC4xGethState *s = opaque;

    for (unsigned q = 0; q < TC4X_GETH_CHANNELS; q++) {
        if (s->rx_fifo[q].count) {
            return true;
        }
    }
    return false;
}

static const VMStateDescription vmstate_geth_rx_fifos = {
    .name = TYPE_TC4X_GETH "/rx-fifos", .version_id = 1,
    .minimum_version_id = 1, .needed = geth_rx_fifos_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(rx_pending, TC4xGethState),
        VMSTATE_STRUCT_ARRAY(rx_fifo, TC4xGethState, TC4X_GETH_CHANNELS,
                             1, vmstate_geth_rx_fifo, TC4xGethRxFifo),
        VMSTATE_END_OF_LIST()
    },
};

static int geth_post_load(void *opaque, int version_id)
{
    TC4xGethState *s = opaque;
    if (version_id < 3 && (s->rst[2] & 1)) {
        /* Older models kept completed KRST requests set until STATCLR. */
        s->rst[0] &= ~1u;
        s->rst[1] &= ~1u;
    }
    for (unsigned n = 0; n < TC4X_GETH_CHANNELS; n++) {
        if (s->channel[n].tx_len > TC4X_GETH_MAX_FRAME ||
            s->channel[n].rx.head >= TC4X_GETH_RX_CACHE ||
            s->channel[n].rx.count > TC4X_GETH_RX_CACHE) {
            return -EINVAL;
        }
    }
    for (unsigned q = 0; q < TC4X_GETH_CHANNELS; q++) {
        TC4xGethRxFifo *f = &s->rx_fifo[q];
        unsigned used = 0;

        if (f->read >= TC4X_GETH_RX_FIFO_BYTES ||
            f->head >= TC4X_GETH_RX_FIFO_PACKETS ||
            f->count > TC4X_GETH_RX_FIFO_PACKETS) {
            return -EINVAL;
        }
        for (unsigned i = 0; i < f->count; i++) {
            TC4xGethRxPacket *p =
                &f->packet[(f->head + i) % TC4X_GETH_RX_FIFO_PACKETS];
            if (p->length < 14 || p->length > TC4X_GETH_MAX_FRAME - 4 ||
                (p->flags & ~(RX_PACKET_TIMESTAMP | RX_PACKET_FCS))) {
                return -EINVAL;
            }
            used += geth_rx_charge(p->length);
        }
        if (used != f->used || used > TC4X_GETH_RX_FIFO_BYTES) {
            return -EINVAL;
        }
    }
    if (s->ts_epoch < 0 ||
        s->ts_epoch > qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) ||
        s->ts_fraction >= geth_ts_rollover(s)) {
        return -EINVAL;
    }
    for (unsigned p = 0; p < 2; p++) {
        TC4xGethMdio *m = &s->mdio[p];

        if (m->active &&
            (!(MDIO_REG(m, 0x204) & MDIO_BUSY) ||
             m->frame_count < 1 || m->frame_count > 2 ||
             m->frame_index >= m->frame_count ||
             (m->preamble != 1 && m->preamble != 32) ||
             m->bit >= m->preamble + 32 ||
             m->half_divider < 2 || m->half_divider > 101 ||
             m->remaining > m->half_divider ||
             (m->fraction && m->fraction >= m->period) ||
             m->epoch < 0 || m->epoch > qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) ||
             (timer_pending(m->timer) && !m->period))) {
            return -EINVAL;
        }
        if (!m->active && (m->mdc || timer_pending(m->timer))) {
            return -EINVAL;
        }
        for (unsigned g = 0; g < 8; g++) {
            if ((m->status[g] | m->enable[g]) & ~(g ? 0xfff : 0x3fff)) {
                return -EINVAL;
            }
        }
        geth_mdio_pins(m);
        geth_mdio_schedule(m);
    }
    /* This is derived from the already serialized timer, including legacy
     * streams; no new VMState field or format version is necessary. */
    s->dma_deadline = timer_pending(s->dma_timer) ?
                      timer_expire_time_ns(s->dma_timer) : 0;
    geth_update_irq(s);
    geth_schedule_reset(s);
    geth_schedule_dma(s);
    return 0;
}

static int geth_pre_load(void *opaque)
{
    TC4xGethState *s = opaque;

    timer_del(s->rx_resume_timer);
    s->rx_backpressure = false;
    s->rx_service_pending = 0;
    s->rx_pending = 0;
    memset(s->rx_fifo, 0, sizeof(s->rx_fifo));
    /* Legacy streams have no SMA subsection and leave both controllers idle. */
    for (unsigned p = 0; p < 2; p++) {
        geth_mdio_reset(&s->mdio[p]);
        s->mdio[p].input = true;
    }
    return 0;
}

static const VMStateDescription vmstate_geth_mdio_port = {
    .name = TYPE_TC4X_GETH "/mdio-port", .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(frames, TC4xGethMdio, 2),
        VMSTATE_UINT16_ARRAY(status, TC4xGethMdio, 8),
        VMSTATE_UINT16_ARRAY(enable, TC4xGethMdio, 8),
        VMSTATE_UINT16(received, TC4xGethMdio),
        VMSTATE_UINT8(frame_count, TC4xGethMdio),
        VMSTATE_UINT8(frame_index, TC4xGethMdio),
        VMSTATE_UINT8(bit, TC4xGethMdio),
        VMSTATE_UINT8(preamble, TC4xGethMdio),
        VMSTATE_UINT8(half_divider, TC4xGethMdio),
        VMSTATE_BOOL(active, TC4xGethMdio),
        VMSTATE_BOOL(read, TC4xGethMdio),
        VMSTATE_BOOL(input, TC4xGethMdio),
        VMSTATE_BOOL(ack, TC4xGethMdio),
        VMSTATE_BOOL(mdc, TC4xGethMdio),
        VMSTATE_UINT64(remaining, TC4xGethMdio),
        VMSTATE_UINT64(fraction, TC4xGethMdio),
        VMSTATE_UINT64(period, TC4xGethMdio),
        VMSTATE_INT64(epoch, TC4xGethMdio),
        VMSTATE_TIMER_PTR(timer, TC4xGethMdio),
        VMSTATE_END_OF_LIST()
    },
};

static bool geth_mdio_needed(void *opaque)
{
    return true;
}

static const VMStateDescription vmstate_geth_mdio = {
    .name = TYPE_TC4X_GETH "/mdio", .version_id = 1, .minimum_version_id = 1,
    .needed = geth_mdio_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(mdio, TC4xGethState, 2, 1,
                             vmstate_geth_mdio_port, TC4xGethMdio),
        VMSTATE_END_OF_LIST()
    },
};

static int geth_pre_save(void *opaque)
{
    TC4xGethState *s = opaque;
    /* The migration format stores the next edge, including for old readers.
     * Do not advance hardware state while other devices are serialized. */
    for (unsigned p = 0; p < 2; p++) {
        TC4xGethMdio *m = &s->mdio[p];
        if (m->active && timer_pending(m->timer)) {
            timer_mod(m->timer, geth_mdio_deadline(m));
        }
    }
    return 0;
}

static const VMStateDescription vmstate_geth = {
    .name = TYPE_TC4X_GETH, .version_id = 3, .minimum_version_id = 2,
    .pre_save = geth_pre_save,
    .pre_load = geth_pre_load,
    .post_load = geth_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(clc, TC4xGethState),
        VMSTATE_UINT32_ARRAY(rst, TC4xGethState, 3),
        VMSTATE_UINT32(macen, TC4xGethState),
        VMSTATE_UINT32(protse, TC4xGethState),
        VMSTATE_UINT32_ARRAY(accen, TC4xGethState, 11 * 8),
        VMSTATE_UINT32_ARRAY(core, TC4xGethState, 0x10000 / 4),
        VMSTATE_CLOCK(fgeth, TC4xGethState),
        VMSTATE_TIMER_PTR(reset_timer, TC4xGethState),
        VMSTATE_TIMER_PTR(dma_timer, TC4xGethState),
        VMSTATE_UINT8(tx_pending, TC4xGethState),
        VMSTATE_UINT64(ts_seconds, TC4xGethState),
        VMSTATE_UINT32(ts_fraction, TC4xGethState),
        VMSTATE_UINT32(ts_addend, TC4xGethState),
        VMSTATE_INT64(ts_epoch, TC4xGethState),
        VMSTATE_STRUCT_ARRAY(channel, TC4xGethState, TC4X_GETH_CHANNELS,
                             1, vmstate_geth_channel, TC4xGethChannel),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_geth_mdio, &vmstate_geth_rx_fifos, NULL
    },
};

static const Property geth_props[] = {
    DEFINE_NIC_PROPERTIES(TC4xGethState, conf),
    DEFINE_PROP_MACADDR("rx-trace-dst", TC4xGethState, rx_trace_dst),
    DEFINE_PROP_UINT32("rx-trace-length", TC4xGethState, rx_trace_length, 0),
};

static void geth_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = geth_realize;
    dc->unrealize = geth_unrealize;
    device_class_set_legacy_reset(dc, geth_reset);
    dc->vmsd = &vmstate_geth;
    device_class_set_props(dc, geth_props);
}

static const TypeInfo geth_info = {
    .name = TYPE_TC4X_GETH, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xGethState), .instance_init = geth_init,
    .instance_finalize = geth_finalize, .class_init = geth_class_init,
};

static void geth_register_types(void)
{
    type_register_static(&geth_info);
}
type_init(geth_register_types)
