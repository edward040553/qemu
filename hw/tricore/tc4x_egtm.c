/*
 * TC4Z EGTM: common clocks, TBU and internally clocked TOM up counters.
 * Register layout follows the TC4ZxA IfxEgtm SFR definitions. TIM implements
 * software-input write capture in TIEM; external pin capture, full filter
 * timing and the ATOM waveform engine remain configuration only. Internally
 * clocked TOM PWM outputs can trigger QSPI and CAN through native wrapper
 * multiplexers. The wrapper implements KRST/GRST completion. TC49's full GTM
 * also implements the dependent TBU CH3 modulo counter. Other waveform modes
 * and access enforcement remain absent.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_egtm.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"

enum {
    TOM_CTRL, TOM_SR0, TOM_SR1, TOM_CM0, TOM_CM1, TOM_CN0, TOM_STAT,
    TOM_NOTIFY, TOM_EN, TOM_FORCE, TOM_MODE, TOM_RESERVED, TOM_CTRL_SR,
};
enum {
    TGC_GLB, TGC_ACT, TGC_FUPD, TGC_TRIG,
    TGC_ENDIS_CTRL, TGC_ENDIS_STAT, TGC_OUTEN_CTRL, TGC_OUTEN_STAT,
};
enum {
    TBU_CHEN, TBU_CH0_CTRL, TBU_CH0_BASE, TBU_CH1_CTRL, TBU_CH1_BASE,
    TBU_CH2_CTRL, TBU_CH2_BASE,
};
enum {
    TBU_CH3_CTRL, TBU_CH3_BASE, TBU_CH3_BASE_MARK, TBU_CH3_BASE_CAPTURE,
};
enum {
    TIM_GPR0, TIM_GPR1, TIM_CNT, TIM_ECNT, TIM_CNTS, TIM_TDUC, TIM_TDUV,
    TIM_FLT_RE, TIM_FLT_FE, TIM_CTRL, TIM_ECTRL, TIM_NOTIFY, TIM_IRQ_EN,
    TIM_FORCINT, TIM_IRQ_MODE, TIM_EIRQ_EN,
};
enum {
    TIM_NOTIFY_NEWVAL = 1U << 0,
    TIM_NOTIFY_ECNTOFL = 1U << 1,
    TIM_NOTIFY_CNTOFL = 1U << 2,
    TIM_NOTIFY_GPROFL = 1U << 3,
    TIM_NOTIFY_TODET = 1U << 4,
    TIM_NOTIFY_GLITCHDET = 1U << 5,
    TIM_NOTIFY_MASK = 0x3f,
};

/* One-shot, up/down, additional trigger and external signal engines are absent. */
#define TOM_UNIMPLEMENTED_MODES 0x3e3c0080U

/*
 * Two-bit command fields: 01 disables, 10 enables, 00/11 leave unchanged.
 * Status reads 00 for disabled and 11 for enabled.
 */
static uint32_t egtm_command(uint32_t old, uint32_t value, unsigned pairs)
{
    for (unsigned i = 0; i < pairs * 2; i += 2) {
        switch ((value >> i) & 3) {
        case 1:
            old &= ~(3U << i);
            break;
        case 2:
            old |= 3U << i;
            break;
        }
    }
    return old;
}

/* ENDIS/OUTEN control registers store commands, unlike their status words. */
static uint32_t egtm_control(uint32_t old, uint32_t value)
{
    for (unsigned i = 0; i < 16; i += 2) {
        if (((value >> i) & 3) != 3) {
            old = (old & ~(3U << i)) | (value & (3U << i));
        }
    }
    return old;
}

/*
 * Internal periods use 2^-16 ns units. This retains sub-nanosecond phase
 * while accommodating the large CLK_CNT and FXCLK /65536 divisors.
 */
static uint64_t egtm_scale(uint64_t period, uint32_t num, uint32_t den)
{
    uint64_t lo, hi;

    if (!den) {
        return 0;
    }
    mulu64(&lo, &hi, period, num);
    if (!hi) {
        return den == 1 ? lo : lo / den;
    }
    divu128(&lo, &hi, den);
    return hi ? 0 : lo;
}

static uint64_t egtm_global_period(TC4xEgtmState *s)
{
    unsigned div = s->arch[0x2c / 4] & 3;
    uint64_t p = clock_get(s->fegtm) >> 16;

    if ((s->clc & 1) || !div) {
        return 0;
    }
    p = egtm_scale(p, div, 1);
    return egtm_scale(p, s->cmu[1], s->cmu[2]);
}

static uint64_t egtm_clk_period(TC4xEgtmState *s, unsigned clk)
{
    uint32_t ctrl = s->cmu[3 + clk];

    if (((s->cmu[0] >> (2 * clk)) & 3) != 3 ||
        (ctrl & 0x03000000) || (s->cmu[19] & (1U << clk))) {
        return 0; /* External clock inputs/dividers are not connected. */
    }
    return egtm_scale(egtm_global_period(s), (ctrl & 0xffffff) + 1, 1);
}

static uint64_t egtm_tom_period(TC4xEgtmState *s, unsigned channel)
{
    unsigned cluster = channel / 16;
    unsigned src = (s->tom[channel].reg[TOM_CTRL] >> 12) & 15;
    unsigned select = s->cmu[17] & 15;
    uint32_t *ccm = &s->ccm[cluster * 12];
    uint64_t p;

    if (src > 4 || ((s->cmu[0] >> 22) & 3) != 3 ||
        !((s->arch[11] >> (2 * cluster)) & 3) ||
        !(ccm[10] & 2) || ccm[9]) {
        return 0;
    }
    if (select > 8) {
        return 0;
    }
    p = select ? egtm_clk_period(s, select - 1) : egtm_global_period(s);
    return egtm_scale(p, 1U << (4 * src), 1);
}

static uint64_t egtm_ticks(TC4xEgtmCounter *c, int64_t now, uint64_t period)
{
    uint64_t elapsed = MAX(now - c->epoch, 0);
    uint64_t lo = elapsed << 16;
    uint64_t hi = elapsed >> 48;

    c->epoch = now;
    if (!period) {
        return 0;
    }
    lo += c->fraction;
    hi += lo < c->fraction;
    if (!hi) {
        c->fraction = lo % period;
        return lo / period;
    }
    c->fraction = divu128(&lo, &hi, period);
    return lo;
}

static uint32_t *egtm_tgc(TC4xEgtmState *s, unsigned channel)
{
    return &s->tgc[(channel / 8) * 8];
}

static bool egtm_tom_running(TC4xEgtmState *s, unsigned channel)
{
    uint32_t *r = s->tom[channel].reg;
    uint32_t en = egtm_tgc(s, channel)[TGC_ENDIS_STAT];

    /*
     * External reset/gating, up/down and bit-reversed modes need their
     * respective signal engines. Do not simulate them as an up counter.
     */
    return ((en >> (2 * (channel % 8))) & 3) == 3 && r[TOM_CM0] > 1 &&
           !(r[TOM_CTRL] & TOM_UNIMPLEMENTED_MODES);
}

static int egtm_qspi_channel(TC4xEgtmState *s, unsigned i)
{
    unsigned sel = s->mux[(0x1580 - 0x1000) / 4 + i];

    /* TC4Zx iLLD IfxEgtm_Cfg_Qspi[0..7]Trigger, indexed by SEL. */
    switch (sel) {
    case 4: return 15 - i;
    case 5: return 16 + 15 - i;
    case 9: return 8 + i;
    case 10: return 16 + 8 + i;
    case 11: return 32 + 15 - i;
    case 12: return 32 + 8 + i;
    }
    /* ATOM selections need the ATOM waveform engine. SEL=0 disconnects. */
    return -1;
}

static int egtm_can_channel(TC4xEgtmState *s, unsigned i)
{
    unsigned sel = s->mux[(0x1480 - 0x1000) / 4 + i];

    /* TC4Zx iLLD: SEL 4..6 select TOM0..2; pairs of modules repeat. */
    return sel >= 4 && sel <= 6 ? (sel - 4) * 16 + 15 - (i % 8) : -1;
}

static void egtm_trigger_outputs(TC4xEgtmState *s)
{
    for (unsigned i = 0; i < 8; i++) {
        int channel = egtm_qspi_channel(s, i);
        bool level = channel >= 0 && (s->tom[channel].reg[TOM_STAT] & 1);
        if (level != s->qspi_level[i]) {
            s->qspi_level[i] = level;
            qemu_set_irq(s->qspi_trigger[i], level);
        }
    }
    for (unsigned i = 0; i < 20; i++) {
        int channel = egtm_can_channel(s, i);
        bool level = channel >= 0 && (s->tom[channel].reg[TOM_STAT] & 1);
        if (level != s->can_level[i]) {
            s->can_level[i] = level;
            qemu_set_irq(s->can_trigger[i], level);
        }
    }
}

static void egtm_tom_output(TC4xEgtmState *s, unsigned n)
{
    uint32_t *r = s->tom[n].reg, *g = egtm_tgc(s, n);
    unsigned shift = 2 * (n % 8);
    bool inactive = !(r[TOM_CTRL] & (1U << 11));
    bool enabled = ((g[TGC_ENDIS_STAT] >> shift) & 3) == 3;
    bool output = ((g[TGC_OUTEN_STAT] >> shift) & 3) == 3;
    bool level;

    if (!enabled && !(r[TOM_CTRL] & (1U << 31))) {
        s->tom_level[n] = inactive;
    }
    level = output ? s->tom_level[n] : inactive;
    if (level != (r[TOM_STAT] & 1)) {
        r[TOM_STAT] = (r[TOM_STAT] & ~1U) | level;
        egtm_trigger_outputs(s);
    }
}

static void egtm_tom_compare(TC4xEgtmState *s, unsigned n, bool period)
{
    uint32_t *r = s->tom[n].reg;
    bool sl = !!(r[TOM_CTRL] & (1U << 11));

    s->tom_level[n] = period && r[TOM_CM1] ? sl : !sl;
    egtm_tom_output(s, n);
}

static void egtm_irq_level(TC4xEgtmState *s, unsigned pair)
{
    bool level = false;

    for (unsigned n = pair * 2; n < pair * 2 + 2; n++) {
        uint32_t *r = s->tom[n].reg;
        uint32_t *t = &s->tim[n * 16];

        level |= r[TOM_MODE] == 0 && (r[TOM_NOTIFY] & r[TOM_EN]);
        level |= (t[TIM_IRQ_MODE] & 3) == 0 &&
                 (t[TIM_NOTIFY] & t[TIM_IRQ_EN] & TIM_NOTIFY_MASK);
    }
    /* The SRC latches a request on assertion; do not reassert on MMIO reads. */
    if (level != s->irq_level[pair]) {
        s->irq_level[pair] = level;
        qemu_set_irq(s->irq[pair], level);
    }
}

static void egtm_notify(TC4xEgtmState *s, unsigned channel, uint32_t events)
{
    uint32_t *r = s->tom[channel].reg;
    uint32_t old = r[TOM_NOTIFY];
    unsigned mode = r[TOM_MODE];
    bool pulse;

    r[TOM_NOTIFY] |= events;
    if (mode == 1) {
        /*
         * Pulse mode retains masked events for polling; enabled events
         * automatically clear their notification after the pulse.
         */
        r[TOM_NOTIFY] &= ~r[TOM_EN];
    }
    pulse = mode && (events & r[TOM_EN]);
    if (mode == 3) {
        pulse &= !(old & r[TOM_EN]);
    }
    if (pulse) {
        qemu_irq_pulse(s->irq[channel / 2]);
        /* Preserve the level request from the other channel in this pair. */
        if (s->irq_level[channel / 2]) {
            qemu_irq_raise(s->irq[channel / 2]);
        }
    }
    egtm_irq_level(s, channel / 2);
}

static bool egtm_tim_input_level(TC4xEgtmState *s, unsigned channel)
{
    unsigned cluster = channel / 8;
    unsigned shift = (channel % 8) * 4;
    uint32_t field = (s->tim_in_src[cluster] >> shift) & 0xf;

    /* MODE_x=11 selects VAL_x; VAL_x=11 means signal level one. */
    return (field & 0xc) == 0xc && (field & 3) == 3;
}

static void egtm_tim_notify(TC4xEgtmState *s, unsigned channel,
                            uint32_t events)
{
    uint32_t *r = &s->tim[channel * 16];
    uint32_t old = r[TIM_NOTIFY];
    unsigned mode = r[TIM_IRQ_MODE] & 3;
    bool pulse;

    events &= TIM_NOTIFY_MASK;
    r[TIM_NOTIFY] |= events;
    if (mode == 1) {
        /*
         * Pulse mode retains masked events for polling; enabled events
         * automatically clear their notification after the pulse.
         */
        r[TIM_NOTIFY] &= ~(r[TIM_IRQ_EN] & TIM_NOTIFY_MASK);
    }
    pulse = mode && (events & r[TIM_IRQ_EN]);
    if (mode == 3) {
        pulse &= !(old & r[TIM_IRQ_EN]);
    }
    if (pulse) {
        qemu_irq_pulse(s->irq[channel / 2]);
        /* Preserve the level request from the other channel in this pair. */
        if (s->irq_level[channel / 2]) {
            qemu_irq_raise(s->irq[channel / 2]);
        }
    }
    egtm_irq_level(s, channel / 2);
}

static uint32_t egtm_tim_tbu0(TC4xEgtmState *s, uint32_t ctrl)
{
    uint32_t value = s->tbu[TBU_CH0_BASE];

    return (ctrl & (1U << 7)) ? value >> 3 : value;
}

static uint32_t egtm_tim_source(TC4xEgtmState *s, unsigned channel,
                                uint32_t select, bool extended,
                                bool gpr0)
{
    uint32_t *r = &s->tim[channel * 16];
    uint32_t ctrl = r[TIM_CTRL];
    uint32_t ecnt = r[TIM_ECNT] & 0xff;
    uint32_t level = egtm_tim_input_level(s, channel);

    if (extended) {
        switch (select) {
        case 0:
            return ecnt;
        case 1:
            return level;
        default:
            return 0;
        }
    }

    switch (select) {
    case 0:
        return egtm_tim_tbu0(s, ctrl);
    case 1:
        return s->tbu[TBU_CH1_BASE];
    case 2:
        return s->tbu[TBU_CH2_BASE];
    case 3:
        return gpr0 ? r[TIM_CNTS] : r[TIM_CNT];
    }
    return 0;
}

static uint32_t egtm_tim_capture(TC4xEgtmState *s, unsigned channel)
{
    uint32_t *r = &s->tim[channel * 16];
    uint32_t ctrl = r[TIM_CTRL];
    uint32_t ecnt = (r[TIM_ECNT] & 0xff) << 24;
    uint32_t events = 0;

    r[TIM_CNTS] = ecnt | (r[TIM_CNT] & 0xffffff);
    r[TIM_GPR0] = ecnt |
        (egtm_tim_source(s, channel, (ctrl >> 8) & 3,
                         ctrl & (1U << 28), true) & 0xffffff);
    r[TIM_GPR1] = ecnt |
        (egtm_tim_source(s, channel, (ctrl >> 10) & 3,
                         ctrl & (1U << 29), false) & 0xffffff);
    if (r[TIM_NOTIFY] & TIM_NOTIFY_NEWVAL) {
        events |= TIM_NOTIFY_GPROFL;
    }
    return events | TIM_NOTIFY_NEWVAL;
}

static void egtm_tim_edge(TC4xEgtmState *s, unsigned channel, bool level)
{
    uint32_t *r = &s->tim[channel * 16];
    uint32_t ctrl = r[TIM_CTRL];
    uint32_t ecnt = r[TIM_ECNT] & 0xffff;
    uint32_t events = 0;
    bool enabled = !!(ctrl & 1);
    bool active;

    ecnt = (ecnt + 1) & 0xffff;
    if (!ecnt) {
        events |= TIM_NOTIFY_ECNTOFL;
    }
    r[TIM_ECNT] = (ecnt & ~1U) | level;
    if (!enabled || (ctrl & (1U << 19)) || ((ctrl >> 1) & 7) != 2) {
        if (events) {
            egtm_tim_notify(s, channel, events);
        }
        return;
    }

    active = (ctrl & (1U << 14)) ||
             (!!(ctrl & (1U << 13)) == level);
    if (!active) {
        egtm_tim_notify(s, channel, events);
        return;
    }

    if ((r[TIM_CNT] & 0xffffff) == 0xffffff) {
        events |= TIM_NOTIFY_CNTOFL;
    }
    r[TIM_CNT] = (r[TIM_CNT] + 1) & 0xffffff;
    events |= egtm_tim_capture(s, channel);
    egtm_tim_notify(s, channel, events);
}

static void egtm_tim_write_in_src(TC4xEgtmState *s, unsigned cluster,
                                  uint32_t value)
{
    uint32_t old = s->tim_in_src[cluster];
    uint32_t next = old;

    for (unsigned channel = 0; channel < 8; channel++) {
        unsigned shift = channel * 4;

        for (unsigned bit = 0; bit < 4; bit += 2) {
            unsigned command = (value >> (shift + bit)) & 3;

            if (command == 1) {
                next &= ~(3U << (shift + bit));
            } else if (command == 2) {
                next |= 3U << (shift + bit);
            }
        }
    }
    s->tim_in_src[cluster] = next;

    for (unsigned channel = 0; channel < 8; channel++) {
        unsigned global = cluster * 8 + channel;
        unsigned shift = channel * 4;
        bool old_level = (old >> shift & 0xc) == 0xc &&
                         (old >> shift & 3) == 3;
        bool new_level = (next >> shift & 0xc) == 0xc &&
                         (next >> shift & 3) == 3;

        if (old_level != new_level) {
            egtm_tim_edge(s, global, new_level);
        }
    }
}

static unsigned egtm_distance(unsigned count, unsigned compare)
{
    unsigned distance = (compare - count) & 0xffff;
    return distance ? distance : 0x10000;
}

static void egtm_shadow(TC4xEgtmTom *ch)
{
    ch->reg[TOM_CM0] = ch->reg[TOM_SR0];
    ch->reg[TOM_CM1] = ch->reg[TOM_SR1];
    ch->reg[TOM_CTRL] = (ch->reg[TOM_CTRL] & ~0xf800U) |
                       ch->reg[TOM_CTRL_SR];
}

static bool egtm_tom_needs_timer(TC4xEgtmState *s, unsigned n)
{
    uint32_t *r = s->tom[n].reg;
    bool update = (egtm_tgc(s, n)[TGC_GLB] >> (16 + 2 * (n % 8))) & 2;

    if (r[TOM_EN] || (update && (r[TOM_CM0] != r[TOM_SR0] ||
        r[TOM_CM1] != r[TOM_SR1] ||
        (r[TOM_CTRL] & 0xf800) != r[TOM_CTRL_SR]))) {
        return true;
    }
    for (unsigned i = 0; i < 8; i++) {
        if (egtm_qspi_channel(s, i) == n) {
            return true;
        }
    }
    for (unsigned i = 0; i < 20; i++) {
        if (egtm_can_channel(s, i) == n) {
            return true;
        }
    }
    return false;
}

/*
 * No IRQ, output consumer or pending shadow change observes individual edges.
 * Fold whole periods arithmetically, retaining CN0, notifications and OL. This
 * avoids millions of host callbacks for the image's constant PWM channels.
 */
static void egtm_tom_catch_up(TC4xEgtmState *s, unsigned n, uint64_t ticks)
{
    uint32_t *r = s->tom[n].reg;
    unsigned d0 = r[TOM_CN0] >= r[TOM_CM0] ? 1 : r[TOM_CM0] - r[TOM_CN0];
    unsigned d1 = egtm_distance(r[TOM_CN0], r[TOM_CM1]);
    unsigned events = ticks >= d1 && d1 <= d0 ? 2 : 0;

    if (ticks < d0) {
        r[TOM_CN0] = (r[TOM_CN0] + ticks) & 0xffff;
        if (events) {
            egtm_tom_compare(s, n, false);
        }
    } else {
        ticks -= d0;
        events |= 1;
        if (!r[TOM_CM1] ||
            (r[TOM_CM1] <= r[TOM_CM0] && ticks >= r[TOM_CM1])) {
            events |= 2;
        }
        r[TOM_CN0] = ticks % r[TOM_CM0];
        egtm_tom_compare(s, n, true);
        if (r[TOM_CM1] && r[TOM_CM1] < r[TOM_CM0] &&
            r[TOM_CN0] >= r[TOM_CM1]) {
            egtm_tom_compare(s, n, false);
        }
    }
    egtm_notify(s, n, events);
}

static void egtm_sync(TC4xEgtmState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (unsigned n = 0; n < 3; n++) {
        uint32_t ctrl = s->tbu[1 + n * 2];
        bool enabled = ((s->tbu[0] >> (n * 2)) & 3) == 3;
        uint64_t period = enabled && !(n && (ctrl & 1)) ?
            egtm_clk_period(s, (ctrl >> 1) & 7) : 0;
        uint64_t ticks = egtm_ticks(&s->tbu_time[n], now, period);
        /*
         * LOW_RES selects timestamp bits, not the 27-bit CH0_BASE width.
         * CH1/2 forward/backward mode waits for external direction events.
         */
        s->tbu[2 + n * 2] = (s->tbu[2 + n * 2] + ticks) &
                            (n ? 0xffffff : 0x7ffffff);
    }
    for (unsigned n = 0; n < 48; n++) {
        TC4xEgtmTom *ch = &s->tom[n];
        uint32_t *r = ch->reg;
        uint64_t period = egtm_tom_running(s, n) ? egtm_tom_period(s, n) : 0;
        uint64_t ticks = egtm_ticks(&ch->time, now, period);

        while (ticks && egtm_tom_running(s, n)) {
            if (!egtm_tom_needs_timer(s, n)) {
                egtm_tom_catch_up(s, n, ticks);
                break;
            }
            unsigned d0 = r[TOM_CN0] >= r[TOM_CM0] ? 1 :
                          r[TOM_CM0] - r[TOM_CN0];
            unsigned d1 = egtm_distance(r[TOM_CN0], r[TOM_CM1]);
            unsigned distance = MIN(d0, d1);
            unsigned events = 0;

            if (ticks < distance) {
                r[TOM_CN0] = (r[TOM_CN0] + ticks) & 0xffff;
                break;
            }
            ticks -= distance;
            r[TOM_CN0] = (r[TOM_CN0] + distance) & 0xffff;
            if (distance == d1) {
                events |= 2;
                if (distance != d0) {
                    egtm_tom_compare(s, n, false);
                }
            }
            if (distance == d0) {
                events |= 1;
                r[TOM_CN0] = 0;
                if (!r[TOM_CM1]) {
                    events |= 2;
                }
                if ((egtm_tgc(s, n)[TGC_GLB] >> (16 + 2 * (n % 8))) & 2) {
                    egtm_shadow(ch);
                }
                egtm_tom_compare(s, n, true);
            }
            egtm_notify(s, n, events);
        }
    }
}

static void egtm_schedule(TC4xEgtmState *s)
{
    int64_t next = INT64_MAX;

    for (unsigned n = 0; n < 48; n++) {
        TC4xEgtmTom *ch = &s->tom[n];
        uint32_t *r = ch->reg;
        uint64_t period, lo, hi, delay;
        unsigned distance;

        if (!egtm_tom_running(s, n) || !egtm_tom_needs_timer(s, n)) {
            continue;
        }
        period = egtm_tom_period(s, n);
        if (!period) {
            continue;
        }
        distance = MIN(r[TOM_CN0] >= r[TOM_CM0] ? 1 :
                       r[TOM_CM0] - r[TOM_CN0],
                       egtm_distance(r[TOM_CN0], r[TOM_CM1]));
        mulu64(&lo, &hi, period, distance);
        hi -= lo < ch->time.fraction;
        lo -= ch->time.fraction;
        /* Saturate a far-future deadline rather than wrap signed time. */
        if (hi >> 15) {
            continue;
        }
        delay = (hi << 48) | (lo >> 16);
        delay += !!(lo & 0xffff);
        delay = MAX(delay, 1);
        /* CN0 and fractional progress were sampled at this channel's
         * epoch. Host time spent servicing other channels/outputs must not
         * be added again to the remaining hardware delay. A deadline that
         * has already elapsed stays due and is caught up by egtm_sync. */
        if (delay < INT64_MAX - ch->time.epoch) {
            next = MIN(next, ch->time.epoch + delay);
        }
    }
    if (next == INT64_MAX) {
        if (timer_pending(s->timer)) {
            timer_del(s->timer);
        }
    } else if (timer_expire_time_ns(s->timer) != next) {
        /* Reads often leave the next edge unchanged. Keep the existing
         * queue entry and avoid waking the main loop for the same deadline.
         * Device access and dispatch are both serialized by the BQL. */
        timer_mod(s->timer, next);
    }
}

static void egtm_timer(void *opaque)
{
    TC4xEgtmState *s = opaque;
    egtm_sync(s);
    egtm_schedule(s);
}

static void egtm_kernel_reset(TC4xEgtmState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    timer_del(s->timer);
    memset(s->arch, 0, sizeof(s->arch));
    memset(s->cmu, 0, sizeof(s->cmu));
    memset(s->tbu, 0, sizeof(s->tbu));
    memset(s->tbu_ch3, 0, sizeof(s->tbu_ch3));
    memset(s->tbu_time, 0, sizeof(s->tbu_time));
    memset(s->tbu_subinc_level, 0, sizeof(s->tbu_subinc_level));
    memset(s->tbu_dir, 0, sizeof(s->tbu_dir));
    memset(s->ccm, 0, sizeof(s->ccm));
    memset(s->tom, 0, sizeof(s->tom));
    memset(s->tgc, 0, sizeof(s->tgc));
    memset(s->tim_in_src, 0, sizeof(s->tim_in_src));
    memset(s->tim, 0, sizeof(s->tim));
    memset(s->atom, 0, sizeof(s->atom));
    memset(s->agc, 0, sizeof(s->agc));
    if (s->has_tbu_ch3) {
        /* CH_MODE is hard-wired to forward/backward mode on CH3. */
        s->tbu_ch3[TBU_CH3_CTRL] = 1;
    }
    for (unsigned n = 0; n < 48; n++) {
        s->tom[n].time.epoch = now;
        s->tom_level[n] = true; /* Disabled channel: inverse SL. */
        s->tom[n].reg[TOM_STAT] = 1;
    }
    for (unsigned n = 0; n < 3; n++) {
        s->tbu_time[n].epoch = now;
    }
    for (unsigned n = 0; n < 24; n++) {
        s->irq_level[n] = false;
        qemu_irq_lower(s->irq[n]);
    }
    for (unsigned n = 0; n < 8; n++) {
        s->qspi_level[n] = false;
        qemu_irq_lower(s->qspi_trigger[n]);
    }
    for (unsigned n = 0; n < 20; n++) {
        s->can_level[n] = false;
        qemu_irq_lower(s->can_trigger[n]);
    }
}

static bool egtm_tbu_channel_enabled(TC4xEgtmState *s, unsigned channel)
{
    return ((s->tbu[TBU_CHEN] >> (2 * channel)) & 3) == 3;
}

static bool egtm_tbu_ch3_enabled(TC4xEgtmState *s)
{
    return s->has_tbu_ch3 && egtm_tbu_channel_enabled(s, 3);
}

static bool egtm_tbu_ch3_uses_ch2(TC4xEgtmState *s)
{
    return !!(s->tbu_ch3[TBU_CH3_CTRL] & (1U << 4));
}

static void egtm_tbu_ch3_capture(TC4xEgtmState *s)
{
    unsigned source = egtm_tbu_ch3_uses_ch2(s) ? 2 : 1;

    s->tbu_ch3[TBU_CH3_BASE_CAPTURE] =
        s->tbu[TBU_CH0_BASE + source * 2] & 0xffffff;
}

static void egtm_tbu_ch3_step(TC4xEgtmState *s)
{
    unsigned source = egtm_tbu_ch3_uses_ch2(s) ? 2 : 1;
    uint32_t mark = s->tbu_ch3[TBU_CH3_BASE_MARK] & 0xffffff;
    uint32_t base = s->tbu_ch3[TBU_CH3_BASE] & 0xffffff;

    if (!egtm_tbu_ch3_enabled(s)) {
        return;
    }
    if (!s->tbu_dir[source - 1]) {
        uint32_t next = (base + 1) & 0xffffff;

        if (next >= mark) {
            s->tbu_ch3[TBU_CH3_BASE] = 0;
            egtm_tbu_ch3_capture(s);
        } else {
            s->tbu_ch3[TBU_CH3_BASE] = next;
        }
    } else {
        uint32_t next = (base - 1) & 0xffffff;

        if (!base || !next) {
            s->tbu_ch3[TBU_CH3_BASE] = mark;
            egtm_tbu_ch3_capture(s);
        } else {
            s->tbu_ch3[TBU_CH3_BASE] = next;
        }
    }
}

static void egtm_tbu_subinc(void *opaque, int input, int level)
{
    TC4xEgtmState *s = opaque;
    unsigned source = input + 1;
    bool rising = level && !s->tbu_subinc_level[input];
    uint32_t *ctrl = &s->tbu[TBU_CH1_CTRL + (source - 1) * 2];
    uint32_t *base = &s->tbu[TBU_CH1_BASE + (source - 1) * 2];
    bool source_running;

    s->tbu_subinc_level[input] = !!level;
    if (!rising) {
        return;
    }
    egtm_sync(s);
    source_running = egtm_tbu_channel_enabled(s, source) && (*ctrl & 1);
    if (source_running) {
        *base = (*base + (s->tbu_dir[input] ? -1 : 1)) & 0xffffff;
    }
    if (source_running && egtm_tbu_ch3_enabled(s) &&
        egtm_tbu_ch3_uses_ch2(s) == (source == 2)) {
        egtm_tbu_ch3_step(s);
    }
    egtm_schedule(s);
}

static void egtm_tbu_dir(void *opaque, int input, int level)
{
    TC4xEgtmState *s = opaque;

    s->tbu_dir[input] = !!level;
}

static bool egtm_reset_pending(TC4xEgtmState *s)
{
    return s->reset_group_pending || (s->rst[0] & s->rst[1] & 1);
}

static void egtm_schedule_reset(TC4xEgtmState *s, bool restart)
{
    uint64_t delay;

    if (!egtm_reset_pending(s) || (s->clc & 1) || !clock_get(s->fegtm)) {
        timer_del(s->reset_timer);
        return;
    }
    if (!restart && timer_pending(s->reset_timer)) {
        return;
    }
    delay = clock_ticks_to_ns(s->fegtm, 4);
    timer_mod(s->reset_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MAX(delay, 1));
}

static void egtm_reset_tick(void *opaque)
{
    TC4xEgtmState *s = opaque;

    egtm_kernel_reset(s);
    s->rst[0] &= ~1U;
    s->rst[1] &= ~1U;
    s->rst[2] |= 1 | (s->reset_group_pending << 8);
    s->reset_group_pending = 0;
    egtm_schedule(s);
}

static void egtm_request_reset(TC4xEgtmState *s)
{
    if (egtm_reset_pending(s)) {
        egtm_schedule_reset(s, false);
    }
}

static void egtm_reset_group(void *opaque, int group, int level)
{
    TC4xEgtmState *s = opaque;
    uint8_t bit = 1U << group;
    bool rising = level && !(s->reset_group_level & bit);

    s->reset_group_level = (s->reset_group_level & ~bit) |
                           (level ? bit : 0);
    if (rising && (s->rst[0] & (1U << (8 + group)))) {
        s->reset_group_pending |= bit;
        egtm_request_reset(s);
    }
}

static void egtm_clock_changed(void *opaque, ClockEvent event)
{
    TC4xEgtmState *s = opaque;

    if (event == ClockPreUpdate) {
        egtm_sync(s);
    } else {
        /* A changed clock starts a new divider phase. */
        for (unsigned n = 0; n < 48; n++) {
            s->tom[n].time.fraction = 0;
        }
        for (unsigned n = 0; n < 3; n++) {
            s->tbu_time[n].fraction = 0;
        }
        egtm_schedule(s);
        timer_del(s->reset_timer);
        egtm_schedule_reset(s, true);
    }
}

/* Returns only documented registers. Padding must never alias a channel. */
static uint32_t *egtm_core_register(TC4xEgtmState *s, hwaddr offset,
                                   uint32_t *mask)
{
    unsigned cluster = offset / 0x20000;
    unsigned off = offset % 0x20000;

    *mask = UINT32_MAX;
    if (cluster == 0) {
        if (off == 8 || off == 12 || off == 0x2c) {
            *mask = off == 8 ? 0xff7 : off == 12 ? 1 : 0x3f;
            return &s->arch[off / 4];
        }
        if (off >= 0x80 && off <= 0xcc && off != 0xc8) {
            *mask = off == 0x80 ? 0xffffff :
                    off == 0xc4 ? 15 : off == 0xcc ? 0x1ff :
                    off == 0xa4 || off == 0xa8 ? 0x3ffffff : 0xffffff;
            return &s->cmu[(off - 0x80) / 4];
        }
        if (off >= 0x100 && off <= 0x118) {
            unsigned reg = (off - 0x100) / 4;
            *mask = reg == TBU_CHEN ? (s->has_tbu_ch3 ? 0xff : 0x3f) :
                    (reg == TBU_CH0_CTRL || reg == TBU_CH1_CTRL ||
                     reg == TBU_CH2_CTRL) ? 15 :
                    reg == 2 ? 0x7ffffff : 0xffffff;
            return &s->tbu[reg];
        }
        if (s->has_tbu_ch3 && off >= 0x11c && off <= 0x128) {
            unsigned reg = (off - 0x11c) / 4;

            *mask = reg == TBU_CH3_CTRL ? 0x11 : 0xffffff;
            return &s->tbu_ch3[reg];
        }
    }
    if (off >= 0x41d0 && off < 0x4200) {
        switch (off) {
        case 0x41e0:
            *mask = 0xff00ff;
            break;
        case 0x41f0:
            *mask = 0x33333333;
            break;
        case 0x41f4:
            *mask = 15;
            break;
        case 0x41f8:
            *mask = 0x87;
            break;
        case 0x41fc:
            *mask = 1;
            break;
        default:
            return NULL;
        }
        return &s->ccm[cluster * 12 + (off - 0x41d0) / 4];
    }
    if (off >= 0x1000 && off < 0x1400) {
        unsigned ch = cluster * 16 + (off - 0x1000) / 0x40;
        unsigned reg = (off & 0x3f) / 4;
        if (reg > TOM_CTRL_SR || reg == TOM_RESERVED) {
            return NULL;
        }
        *mask = reg == TOM_CTRL ? 0xbffef880 : reg <= TOM_CN0 ? 0xffff :
                reg == TOM_STAT ? 1U << 29 : reg == TOM_CTRL_SR ? 0xf800 : 3;
        return &s->tom[ch].reg[reg];
    }
    if (off >= 0x1430 && off < 0x1500) {
        unsigned group = (off - 0x1430) / 0x80;
        unsigned reg = (off - 0x1430) % 0x80;
        if (reg < 0x10 || (reg >= 0x40 && reg < 0x50)) {
            reg = reg < 0x10 ? reg / 4 : 4 + (reg - 0x40) / 4;
            *mask = reg == TGC_GLB || reg == TGC_FUPD ? UINT32_MAX :
                    reg == TGC_ACT ? 0x7ffffff : 0xffff;
            return &s->tgc[(cluster * 2 + group) * 8 + reg];
        }
    }
    if (off >= 0x800 && off < 0xc00 && (off & 0x7f) < 0x40) {
        unsigned reg = (off & 0x7f) / 4;
        unsigned ch = cluster * 8 + (off - 0x800) / 0x80;
        static const uint32_t masks[] = {
            0xffffff, 0xffffff, 0, 0, 0xffffff, 0xffffff, 0x7fffffff,
            0xffffff, 0xffffff, 0xffffffdf, 0xf3cf77ef, 0x3f,
            0x3f, 0x3f, 3, 0x3f,
        };
        *mask = masks[reg];
        return &s->tim[ch * 16 + reg];
    }
    if (off == 0xc04) {
        *mask = UINT32_MAX;
        return &s->tim_in_src[cluster];
    }
    if (off >= 0x1800 && off < 0x1a00) {
        unsigned reg = (off & 0x3f) / 4;
        unsigned ch = cluster * 8 + (off - 0x1800) / 0x40;
        if (!reg || reg > 13) {
            return NULL;
        }
        *mask = reg == 1 ? 0xeffffff7 : reg <= 6 ? 0xffffff :
                reg == 7 ? 0 : reg <= 11 ? 3 : reg == 12 ? 1 : 0xf800;
        return &s->atom[ch * 14 + reg];
    }
    if (off >= 0x1c40 && off < 0x1c60) {
        unsigned reg = (off - 0x1c40) / 4;
        *mask = reg == 0 || reg == 6 ? UINT32_MAX :
                reg == 3 ? 0x7ffffff : 0xffff;
        return &s->agc[cluster * 8 + reg];
    }
    return NULL;
}

static uint64_t egtm_core_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xEgtmState *s = opaque;
    uint32_t mask, *reg = egtm_core_register(s, offset, &mask);
    unsigned cluster = offset / 0x20000;
    unsigned off = offset % 0x20000;

    egtm_sync(s);
    egtm_schedule(s);
    if (offset == 0x5a0 || offset == 0x5a4) {
        uint32_t pending = 0;
        unsigned first = (offset - 0x5a0) * 8;
        /* ICM packs two TOM modules, one bit per channel, into each word. */
        for (unsigned n = first; n < MIN(first + 32, 48); n++) {
            uint32_t *r = s->tom[n].reg;
            if (r[TOM_NOTIFY] & r[TOM_EN]) {
                pending |= 1U << (n - first);
            }
        }
        return pending;
    }
    if (off == 0xc08) {
        return 0; /* TIM channel reset command strobes. */
    }
    if (off == 0xc00) {
        uint32_t value = 0;

        for (unsigned n = 0; n < 8; n++) {
            bool level = egtm_tim_input_level(s, cluster * 8 + n);

            value |= (uint32_t)level << n;
            value |= (uint32_t)level << (8 + n);
            value |= (uint32_t)level << (16 + n);
        }
        return value;
    }
    if (reg) {
        if (off == 0x41f8) {
            return *reg | (((s->arch[11] >> (2 * (offset / 0x20000))) & 3)
                           << 16);
        }
        if (off >= 0x800 && off < 0xc00) {
            unsigned ch = cluster * 8 + (off - 0x800) / 0x80;
            unsigned r = (off & 0x7f) / 4;
            uint32_t value = *reg;

            if (r == TIM_GPR0) {
                /* CPU mode acknowledges captured data by reading GPR0. */
                s->tim[ch * 16 + TIM_NOTIFY] &= ~TIM_NOTIFY_NEWVAL;
                egtm_irq_level(s, ch / 2);
            } else if (r == TIM_ECNT) {
                bool level = egtm_tim_input_level(s, ch);

                value = (value & ~1U) | level;
                *reg = 0;
                egtm_irq_level(s, ch / 2);
            }
            return value;
        }
        return *reg;
    }
    qemu_log_mask(LOG_UNIMP, "tc4x-egtm: core read 0x%" HWADDR_PRIx
                  " not implemented\n", offset);
    return 0;
}

static void egtm_tgc_write(TC4xEgtmState *s, unsigned group, unsigned reg,
                          uint32_t value)
{
    uint32_t *g = &s->tgc[group * 8];

    if (reg == TGC_GLB) {
        g[reg] = egtm_command(g[reg] >> 16, value >> 16, 8) << 16;
        if (value & 1) {
            g[TGC_ENDIS_STAT] = egtm_command(g[TGC_ENDIS_STAT],
                                            g[TGC_ENDIS_CTRL], 8);
            g[TGC_OUTEN_STAT] = egtm_command(g[TGC_OUTEN_STAT],
                                            g[TGC_OUTEN_CTRL], 8);
        }
        for (unsigned i = 0; i < 8; i++) {
            TC4xEgtmTom *ch = &s->tom[group * 8 + i];
            if (value & (1U << (8 + i))) {
                memset(ch->reg, 0, sizeof(ch->reg));
                ch->time.fraction = 0;
                g[TGC_ENDIS_STAT] &= ~(3U << (i * 2));
            }
            if (value & 1) {
                if ((g[TGC_FUPD] >> (2 * i)) & 2) {
                    egtm_shadow(ch);
                    if ((g[TGC_FUPD] >> (16 + 2 * i)) & 2) {
                        ch->reg[TOM_CN0] = 0;
                        ch->time.fraction = 0;
                        egtm_tom_compare(s, group * 8 + i, true);
                    }
                }
            }
            egtm_irq_level(s, (group * 8 + i) / 2);
        }
    } else if (reg == TGC_ACT) {
        g[reg] = value;
        if (value & (1U << 24)) {
            qemu_log_mask(LOG_UNIMP, "tc4x-egtm: TGC timestamp trigger\n");
        }
    } else if (reg == TGC_ENDIS_CTRL || reg == TGC_OUTEN_CTRL) {
        g[reg] = egtm_control(g[reg], value);
    } else {
        g[reg] = egtm_command(g[reg], value, reg == TGC_FUPD ? 16 : 8);
    }
    for (unsigned i = 0; i < 8; i++) {
        egtm_tom_output(s, group * 8 + i);
    }
}

static void egtm_core_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    TC4xEgtmState *s = opaque;
    uint32_t mask, *reg = egtm_core_register(s, offset, &mask);
    unsigned cluster = offset / 0x20000, off = offset % 0x20000;

    egtm_sync(s);
    if (offset == 0x5a0 || offset == 0x5a4) {
        egtm_schedule(s);
        return; /* ICM interrupt summaries are read-only. */
    }
    if (off == 0xc08) {
        for (unsigned n = 0; n < 8; n++) {
            if (value & (1U << n)) {
                memset(&s->tim[(cluster * 8 + n) * 16], 0,
                       16 * sizeof(uint32_t));
                egtm_irq_level(s, (cluster * 8 + n) / 2);
            }
        }
    } else if (off == 0xc04) {
        egtm_tim_write_in_src(s, cluster, value);
    } else if (!reg) {
        qemu_log_mask(LOG_UNIMP, "tc4x-egtm: core write 0x%" HWADDR_PRIx
                      " value 0x%" PRIx64 " not implemented\n", offset, value);
    } else if (offset == 0x80 || offset == 0x100) {
        *reg = egtm_command(*reg, value,
                            offset == 0x80 ? 12 :
                            s->has_tbu_ch3 ? 4 : 3);
    } else if (off >= 0x104 && off <= 0x118) {
        unsigned index = (off - 0x104) / 4;
        unsigned channel = index / 2;
        bool base = index & 1;

        /*
         * CTRL and BASE are writable only while the channel is disabled.
         * Once enabled, BASE reads the live counter.
         */
        if (!egtm_tbu_channel_enabled(s, channel)) {
            *reg = value & mask;
            if (base || off == 0x104 || off == 0x10c || off == 0x114) {
                s->tbu_time[channel].fraction = 0;
            }
        }
    } else if (s->has_tbu_ch3 && off >= 0x11c && off <= 0x128) {
        unsigned index = (off - 0x11c) / 4;
        bool enabled = egtm_tbu_ch3_enabled(s);

        if (index == TBU_CH3_CTRL) {
            if (!enabled) {
                s->tbu_ch3[TBU_CH3_CTRL] = (value & (1U << 4)) | 1;
            }
        } else if (index == TBU_CH3_BASE ||
                   index == TBU_CH3_BASE_MARK) {
            if (!enabled) {
                s->tbu_ch3[index] = value & mask;
            }
        }
    } else if (off >= 0x1430 && off < 0x1500) {
        unsigned index = reg - s->tgc;
        egtm_tgc_write(s, index / 8, index % 8, value & mask);
    } else if (off >= 0x1000 && off < 0x1400) {
        unsigned n = cluster * 16 + (off - 0x1000) / 0x40;
        unsigned r = (off & 0x3f) / 4;
        value &= mask;
        if (r == TOM_NOTIFY || r == TOM_STAT) {
            *reg &= ~value;
        } else if (r == TOM_FORCE) {
            egtm_notify(s, n, value);
        } else {
            if (r == TOM_EN) {
                /* Enabling a source starts with a cleared notification. */
                s->tom[n].reg[TOM_NOTIFY] &= ~(value & ~*reg);
            }
            *reg = value & mask;
        }
        if (r == TOM_CN0 || r == TOM_CTRL) {
            s->tom[n].time.fraction = 0;
        }
        if (r == TOM_CTRL && (value & TOM_UNIMPLEMENTED_MODES)) {
            qemu_log_mask(LOG_UNIMP, "tc4x-egtm: TOM%u unsupported mode\n", n);
        }
        egtm_irq_level(s, n / 2);
        egtm_tom_output(s, n);
    } else if (off >= 0x800 && off < 0xc00) {
        unsigned r = (off & 0x7f) / 4;
        unsigned n = cluster * 8 + (off - 0x800) / 0x80;
        value &= mask;
        if (r == TIM_NOTIFY) {
            *reg &= ~(value & mask);
            egtm_irq_level(s, n / 2);
        } else if (r == TIM_FORCINT) {
            egtm_tim_notify(s, n, value & TIM_NOTIFY_MASK);
        } else {
            bool was_enabled = !!(*reg & 1);

            *reg = value;
            if (r == TIM_CTRL && !was_enabled && (value & 1)) {
                memset(&s->tim[n * 16 + TIM_GPR0], 0,
                       (TIM_ECNT - TIM_GPR0 + 1) * sizeof(uint32_t));
                s->tim[n * 16 + TIM_NOTIFY] &=
                    ~(TIM_NOTIFY_NEWVAL | TIM_NOTIFY_GPROFL);
            }
            if (r == TIM_IRQ_EN || r == TIM_IRQ_MODE) {
                egtm_irq_level(s, n / 2);
            }
        }
    } else if (off >= 0x1800 && off < 0x1a00) {
        unsigned r = (off & 0x3f) / 4;
        if (r == 8) {
            *reg &= ~(value & mask);
        } else if (r == 10) {
            qemu_log_mask(LOG_UNIMP, "tc4x-egtm: ATOM forced interrupt\n");
        } else {
            *reg = value & mask;
        }
    } else if (off >= 0x1c40 && off < 0x1c60) {
        unsigned r = (off - 0x1c40) / 4;
        if (r == 0) {
            *reg = egtm_command(*reg >> 16, value >> 16, 8) << 16;
            for (unsigned i = 0; i < 8; i++) {
                if (value & (1U << (8 + i))) {
                    memset(&s->atom[(cluster * 8 + i) * 14], 0,
                           14 * sizeof(uint32_t));
                }
            }
            if (value & 1) {
                qemu_log_mask(LOG_UNIMP, "tc4x-egtm: ATOM host trigger\n");
            }
        } else if (r == 3) {
            *reg = value & mask;
        } else {
            *reg = egtm_command(*reg, value, r == 6 ? 16 : 8);
            if (r == 2 && (*reg & 0xffff)) {
                qemu_log_mask(LOG_UNIMP,
                              "tc4x-egtm: ATOM engine not implemented\n");
            }
        }
    } else {
        *reg = value & mask;
        if (offset < 0x100) {
            for (unsigned n = 0; n < 48; n++) {
                s->tom[n].time.fraction = 0;
            }
            for (unsigned n = 0; n < 3; n++) {
                s->tbu_time[n].fraction = 0;
            }
        } else if (offset >= 0x104 && offset <= 0x118) {
            s->tbu_time[(offset - 0x104) / 8].fraction = 0;
        }
    }
    egtm_schedule(s);
}

static const MemoryRegionOps egtm_core_ops = {
    .read = egtm_core_read,
    .write = egtm_core_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4,
               .unaligned = false },
};

/* CL0..2, CTRL, WRAP, CTRLGTM, SAFEGTM. Each has PROT then six ACCEN words. */
static const unsigned egtm_ap_base[] = {
    0x20, 0x44, 0x68, 0x1d0, 0x1f4, 0x218, 0x23c,
};

static const uint32_t egtm_accen_mask[] = {
    UINT32_MAX, 0xff, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
};

static uint32_t *egtm_register(TC4xEgtmState *s, hwaddr offset,
                               bool *prot, uint32_t *mask)
{
    unsigned i;

    if (offset == 0x10 || offset == 0x14 || offset == 0x18) {
        *prot = false;
        *mask = offset == 0x10 ? 0xf01 : offset == 0x14 ? 0x80000001 :
                0xf01;
        return &s->rst[(offset - 0x10) / 4];
    }
    if ((offset >= 0x1000 && offset <= 0x1008) ||
        (offset >= 0x1050 && offset <= 0x1058) ||
        (offset >= 0x1100 && offset <= 0x11c0) ||
        (offset >= 0x1200 && offset <= 0x123c) ||
        (offset >= 0x1290 && offset <= 0x12bc) ||
        (offset >= 0x12d0 && offset <= 0x12dc) ||
        (offset >= 0x1480 && offset <= 0x14cc) ||
        (offset >= 0x1580 && offset <= 0x159c) ||
        (offset >= 0x1700 && offset <= 0x1708) ||
        (offset >= 0x1780 && offset <= 0x1794)) {
        *prot = false;
        *mask = (offset >= 0x1200 && offset <= 0x123c) ||
                (offset >= 0x1700 && offset <= 0x1708) ? 0x1f1f1f1f :
                offset >= 0x1100 && offset <= 0x11c0 ? 0x7fff7fff :
                offset >= 0x12d0 && offset <= 0x12dc ? 0x70707 :
                offset >= 0x1480 && offset <= 0x14cc ? 0xf :
                offset >= 0x1580 && offset <= 0x159c ? 0x1f :
                offset >= 0x1780 ? 0x777777 : UINT32_MAX;
        return &s->mux[(offset - 0x1000) / 4];
    }
    if (offset == 0x1c) {
        *prot = true;
        return &s->protse;
    }
    for (i = 0; i < ARRAY_SIZE(egtm_ap_base); i++) {
        unsigned base = egtm_ap_base[i];

        if (offset == base) {
            *prot = true;
            return &s->prot[i];
        }
        if (offset >= base + 4 && offset < base + 0x1c) {
            unsigned reg = (offset - base - 4) / 4;

            *prot = false;
            *mask = egtm_accen_mask[reg];
            return &s->accen[i * 6 + reg];
        }
    }
    return NULL;
}

static uint64_t egtm_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xEgtmState *s = opaque;
    bool prot;
    uint32_t mask;
    uint32_t *reg = egtm_register(s, offset, &prot, &mask);

    if (offset == 0) {
        return s->clc;
    }
    if (offset == 0x18) {
        return s->rst[2];
    }
    if (reg) {
        return *reg;
    }
    qemu_log_mask(LOG_UNIMP, "tc4x-egtm: read offset 0x%" HWADDR_PRIx
                  " not implemented\n", offset);
    return 0;
}

static void egtm_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    TC4xEgtmState *s = opaque;
    bool prot;
    uint32_t mask;
    uint32_t *reg = egtm_register(s, offset, &prot, &mask);

    if (offset == 0) {
        egtm_sync(s);
        s->clc = (value & 9) | ((value & 1) << 1);
        egtm_schedule(s);
        egtm_schedule_reset(s, true);
        return;
    }
    if (offset == 0x10) {
        s->rst[0] = (s->rst[0] & 1) | (value & 0xf00);
        if (value & 1) {
            s->rst[0] |= 1;
        }
        egtm_request_reset(s);
        return;
    }
    if (offset == 0x14) {
        if (value & (1U << 31)) {
            s->rst[2] = 0;
        }
        if (value & 1) {
            s->rst[1] |= 1;
        }
        egtm_request_reset(s);
        return;
    }
    if (offset == 0x18) {
        /* RST_STAT is read-only. */
        return;
    }
    if (reg) {
        bool trigger = (offset >= 0x1480 && offset <= 0x14cc) ||
                       (offset >= 0x1580 && offset <= 0x159c);
        if (trigger) {
            egtm_sync(s);
        }
        if (prot) {
            if (value & (1U << 3)) {
                *reg = (*reg & ~7U) | (value & 7);
            }
            if (value & (1U << 31)) {
                *reg = (*reg & 7) | (value & 0x7fff0000);
            }
        } else {
            *reg = value & mask;
        }
        if (trigger) {
            egtm_trigger_outputs(s);
            egtm_schedule(s);
        }
        return;
    }
    qemu_log_mask(LOG_UNIMP, "tc4x-egtm: write offset 0x%" HWADDR_PRIx
                  " value 0x%" PRIx64 " not implemented\n", offset, value);
}

static const MemoryRegionOps egtm_ops = {
    .read = egtm_read,
    .write = egtm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4,
               .unaligned = false },
};

static void egtm_reset(DeviceState *dev)
{
    TC4xEgtmState *s = TC4X_EGTM(dev);

    timer_del(s->timer);
    timer_del(s->reset_timer);
    s->clc = 3;
    s->protse = 0;
    memset(s->rst, 0, sizeof(s->rst));
    s->reset_group_pending = 0;
    s->reset_group_level = 0;
    memset(s->prot, 0, sizeof(s->prot));
    memset(s->accen, 0, sizeof(s->accen));
    memset(s->mux, 0, sizeof(s->mux));
    egtm_kernel_reset(s);
}

static void egtm_init(Object *obj)
{
    TC4xEgtmState *s = TC4X_EGTM(obj);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, egtm_timer, s);
    s->reset_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, egtm_reset_tick, s);
    s->fegtm = qdev_init_clock_in(DEVICE(s), "fegtm", egtm_clock_changed,
                                s, ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &egtm_ops, s, TYPE_TC4X_EGTM, 0x1800);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    memory_region_init_io(&s->core_mmio, obj, &egtm_core_ops, s,
                          TYPE_TC4X_EGTM "-core", 0x60000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->core_mmio);
    for (unsigned n = 0; n < 24; n++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[n]);
    }
    qdev_init_gpio_out_named(DEVICE(s), s->qspi_trigger, "qspi-trigger", 8);
    qdev_init_gpio_out_named(DEVICE(s), s->can_trigger, "can-trigger", 20);
    qdev_init_gpio_in_named(DEVICE(s), egtm_tbu_subinc, "tbu-subinc", 2);
    qdev_init_gpio_in_named(DEVICE(s), egtm_tbu_dir, "tbu-dir", 2);
    qdev_init_gpio_in_named(DEVICE(s), egtm_reset_group, "reset-group", 4);
}

static void egtm_finalize(Object *obj)
{
    TC4xEgtmState *s = TC4X_EGTM(obj);

    timer_free(s->timer);
    timer_free(s->reset_timer);
}

static const VMStateDescription vmstate_egtm_counter = {
    .name = "tc4x-egtm/counter", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(epoch, TC4xEgtmCounter),
        VMSTATE_UINT64(fraction, TC4xEgtmCounter),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_egtm_tom = {
    .name = "tc4x-egtm/tom", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, TC4xEgtmTom, 13),
        VMSTATE_STRUCT(time, TC4xEgtmTom, 1, vmstate_egtm_counter,
                       TC4xEgtmCounter),
        VMSTATE_END_OF_LIST()
    },
};

static int egtm_pre_load(void *opaque)
{
    TC4xEgtmState *s = opaque;

    timer_del(s->reset_timer);
    s->reset_group_pending = 0;
    s->reset_group_level = 0;
    memset(s->tbu_subinc_level, 0, sizeof(s->tbu_subinc_level));
    memset(s->tbu_dir, 0, sizeof(s->tbu_dir));
    return 0;
}

static int egtm_post_load(void *opaque, int version_id)
{
    TC4xEgtmState *s = opaque;

    if (version_id < 3) {
        for (unsigned n = 0; n < 48; n++) {
            s->tom_level[n] = s->tom[n].reg[TOM_STAT] & 1;
            egtm_tom_output(s, n);
        }
        for (unsigned n = 0; n < 6; n++) {
            uint32_t *g = &s->tgc[n * 8];
            /* Old streams stored the pending command as an enable state. */
            g[TGC_ENDIS_CTRL] = (g[TGC_ENDIS_CTRL] & 0xaaaa) |
                               (~g[TGC_ENDIS_CTRL] & 0x5555);
            g[TGC_OUTEN_CTRL] = (g[TGC_OUTEN_CTRL] & 0xaaaa) |
                               (~g[TGC_OUTEN_CTRL] & 0x5555);
        }
    }
    if (version_id < 4) {
        for (unsigned n = 0; n < 20; n++) {
            int channel = egtm_can_channel(s, n);
            s->can_level[n] = channel >= 0 &&
                             (s->tom[channel].reg[TOM_STAT] & 1);
        }
    }
    if (version_id < 5) {
        memset(s->tbu_ch3, 0, sizeof(s->tbu_ch3));
        memset(s->rst, 0, sizeof(s->rst));
        s->reset_group_pending = 0;
        s->reset_group_level = 0;
        memset(s->tbu_subinc_level, 0, sizeof(s->tbu_subinc_level));
        memset(s->tbu_dir, 0, sizeof(s->tbu_dir));
    }
    if (version_id < 6) {
        memset(s->tim_in_src, 0, sizeof(s->tim_in_src));
    }
    if (s->has_tbu_ch3) {
        s->tbu_ch3[TBU_CH3_CTRL] |= 1;
    }
    if (s->reset_group_pending > 15 || s->reset_group_level > 15) {
        return -EINVAL;
    }
    /* Consumers migrate input levels; loading must not manufacture an edge. */
    egtm_schedule_reset(s, false);
    egtm_schedule(s);
    return 0;
}

static const VMStateDescription vmstate_egtm = {
    .name = TYPE_TC4X_EGTM,
    .version_id = 6,
    .minimum_version_id = 2,
    .pre_load = egtm_pre_load,
    .post_load = egtm_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(clc, TC4xEgtmState),
        VMSTATE_UINT32(protse, TC4xEgtmState),
        VMSTATE_UINT32_ARRAY(prot, TC4xEgtmState, 7),
        VMSTATE_UINT32_ARRAY(accen, TC4xEgtmState, 7 * 6),
        VMSTATE_CLOCK(fegtm, TC4xEgtmState),
        VMSTATE_TIMER_PTR(timer, TC4xEgtmState),
        VMSTATE_TIMER_PTR_V(reset_timer, TC4xEgtmState, 5),
        VMSTATE_BOOL_ARRAY(irq_level, TC4xEgtmState, 24),
        VMSTATE_UINT32_ARRAY(mux, TC4xEgtmState, 0x800 / 4),
        VMSTATE_UINT32_ARRAY(arch, TC4xEgtmState, 12),
        VMSTATE_UINT32_ARRAY(cmu, TC4xEgtmState, 20),
        VMSTATE_UINT32_ARRAY(tbu, TC4xEgtmState, 7),
        VMSTATE_UINT32_ARRAY_V(tbu_ch3, TC4xEgtmState, 4, 5),
        VMSTATE_STRUCT_ARRAY(tbu_time, TC4xEgtmState, 3, 1,
                             vmstate_egtm_counter, TC4xEgtmCounter),
        VMSTATE_BOOL_ARRAY_V(tbu_subinc_level, TC4xEgtmState, 2, 5),
        VMSTATE_BOOL_ARRAY_V(tbu_dir, TC4xEgtmState, 2, 5),
        VMSTATE_UINT32_ARRAY_V(rst, TC4xEgtmState, 3, 5),
        VMSTATE_UINT8_V(reset_group_pending, TC4xEgtmState, 5),
        VMSTATE_UINT8_V(reset_group_level, TC4xEgtmState, 5),
        VMSTATE_UINT32_ARRAY(ccm, TC4xEgtmState, 3 * 12),
        VMSTATE_STRUCT_ARRAY(tom, TC4xEgtmState, 48, 1,
                             vmstate_egtm_tom, TC4xEgtmTom),
        VMSTATE_UINT32_ARRAY(tgc, TC4xEgtmState, 6 * 8),
        VMSTATE_UINT32_ARRAY_V(tim_in_src, TC4xEgtmState, 3, 6),
        VMSTATE_UINT32_ARRAY(tim, TC4xEgtmState, 24 * 16),
        VMSTATE_UINT32_ARRAY(atom, TC4xEgtmState, 24 * 14),
        VMSTATE_UINT32_ARRAY(agc, TC4xEgtmState, 3 * 8),
        VMSTATE_BOOL_ARRAY_V(tom_level, TC4xEgtmState, 48, 3),
        VMSTATE_BOOL_ARRAY_V(qspi_level, TC4xEgtmState, 8, 3),
        VMSTATE_BOOL_ARRAY_V(can_level, TC4xEgtmState, 20, 4),
        VMSTATE_END_OF_LIST()
    },
};

static void egtm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, egtm_reset);
    dc->vmsd = &vmstate_egtm;
}

static const TypeInfo egtm_info = {
    .name = TYPE_TC4X_EGTM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xEgtmState),
    .instance_init = egtm_init,
    .instance_finalize = egtm_finalize,
    .class_init = egtm_class_init,
};

static void egtm_register_types(void)
{
    type_register_static(&egtm_info);
}
type_init(egtm_register_types)
