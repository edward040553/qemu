/*
 * TC4x SMU_SAFE safety alarm IRQ/NMI path (TC4Dx UM v1.1, chapter 42).
 *
 * Implements both SAFE instances, SF alarm groups, configuration locking,
 * START/RUN, software alarms, ASCE, AEX and alarm counters. The normal
 * reaction has functional (zero) latency; a held level sets AEM one fSPB
 * cycle later. Clock changes restart that single-cycle observation window.
 *
 * Recovery timers run from fBACK and produce timeout alarms. RESET0/1
 * requests expose pulses and diagnostics; SMM routes configured RESET1
 * requests to system reset. CPU reset vectors target CPU1..5. FSP/PES,
 * PPU reset, shared/security alarms
 * and APU checks remain
 * unimplemented; attempted unsupported reactions/commands are logged.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "qemu/error-report.h"
#include "exec/cpu-common.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/tricore/tc4x_smu.h"
#include "migration/vmstate.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/runstate.h"

#define SAFE_STRIDE 0x500
#define ASCE (1u << 9)
#define AGC_MASK 0xe0fbe777u
#define STS_MASK 0x000f33ffu
#define AEX_MASK 0x12071207u
#define RT_STATUS(n) (1u << (16 + 2 * (n)))
#define RT_MISSED(n) (1u << (17 + 2 * (n)))

static void smu_alarm(TC4xSmuState *s, unsigned unit, unsigned group,
                      unsigned bit, bool emulated);

static const unsigned aex_bit[5] = { 0, 1, 2, 9, 12 };

uint32_t tc4x_smu_reset_alarm(TC4xSmuState *s, unsigned output)
{
    g_assert(output < 4);
    return (s->recovery[output / 2].reset_alarm >> (16 * (output % 2))) & 0x1f1f;
}

static bool smu_started(TC4xSmuSafe *u)
{
    return u->state != 0;
}

static bool smu_unlocked(TC4xSmuSafe *u)
{
    return (u->keys & 0xff) == 0xbc && (u->keys >> 8) != 0xff;
}

static unsigned smu_reaction(TC4xSmuGroup *g, unsigned bit)
{
    unsigned code = 0;

    for (unsigned n = 0; n < 4; n++) {
        code |= ((g->con[n] >> bit) & 1) << n;
    }
    return code;
}

static uint32_t smu_start_mask(unsigned group)
{
    switch (group) {
    case 0: return 1;          /* CPU0 lockstep */
    case 1: return 1u << 11;   /* CPU0 SRAM uncorrectable error */
    case 8: return 0x7f;       /* CPU0..5 and system watchdog */
    case 10: return 3u << 18;  /* Recovery timer timeouts */
    default: return 0;
    }
}

static void smu_run_outputs(TC4xSmuState *s)
{
    for (unsigned n = 0; n < 4; n++) {
        qemu_set_irq(s->run[n], ((s->safe[n / 2].state >> (2 * (n % 2))) & 3) == 1);
    }
}

static int64_t smu_cycle_ns(TC4xSmuState *s)
{
    uint64_t ns = clock_ticks_to_ns(s->fspb, 1);

    return MAX(1, ns + (clock_ns_to_ticks(s->fspb, ns) < 1));
}

static unsigned smu_rt_divisor(TC4xSmuSafe *u)
{
    return 2u << ((u->rtc >> 2) & 7);
}

static void smu_rt_event(TC4xSmuState *s, unsigned unit,
                         unsigned group, unsigned bit)
{
    TC4xSmuSafe *u = &s->safe[unit];
    TC4xSmuRecovery *r = &s->recovery[unit];
    uint32_t pair = group | (bit << 5);

    for (unsigned n = 0; n < 2; n++) {
        TC4xSmuTimer *t = &r->timer[n];
        bool match = false;

        if (!(u->rtc & (1u << n))) {
            continue;
        }
        for (unsigned i = 0; i < 4; i++) {
            uint32_t value = u->rtac[n * 2 + i / 2] >> (16 * (i % 2));

            match |= (value & 0x3ff) == pair;
        }
        if (!match) {
            continue;
        }
        if (t->running) {
            u->sts |= RT_MISSED(n);
            if (getenv("TC49_DIAG") && s->diag_budget > 0) {
                s->diag_budget--;
                error_report("tc4x-smu: recovery timer unit%u #%u missed "
                             "for SF%u.%u", unit, n, group, bit);
            }
        } else {
            t->running = true;
            if (getenv("TC49_DIAG") && s->diag_budget > 0) {
                s->diag_budget--;
                error_report("tc4x-smu: recovery timer unit%u #%u start for "
                             "SF%u.%u duration=%u div=%u", unit, n, group, bit,
                             u->rtc >> 8, smu_rt_divisor(u));
            }
            t->counter = t->phase = t->ticks = 0;
            t->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            u->sts |= RT_STATUS(n);
        }
    }
}

static void smu_rt_sync(TC4xSmuState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!clock_is_enabled(s->fback)) {
        return;
    }
    for (unsigned unit = 0; unit < 2; unit++) {
        TC4xSmuSafe *u = &s->safe[unit];
        TC4xSmuRecovery *r = &s->recovery[unit];
        unsigned div = smu_rt_divisor(u);
        uint32_t duration = u->rtc >> 8;

        for (unsigned n = 0; n < 2; n++) {
            TC4xSmuTimer *t = &r->timer[n];
            uint64_t ticks, elapsed;

            if (!t->running) {
                continue;
            }
            ticks = clock_ns_to_ticks(s->fback, now - t->epoch);
            elapsed = ticks - t->ticks + t->phase;
            t->ticks = ticks;
            t->phase = elapsed % div;
            if (elapsed / div >= duration - t->counter) {
                t->running = false;
                t->counter = duration;
                r->pending |= 1u << n;
                u->sts &= ~RT_STATUS(n);
            } else {
                t->counter += elapsed / div;
            }
        }
    }
}

static void smu_rt_deliver(TC4xSmuState *s)
{
    if (!clock_is_enabled(s->fspb) || runstate_check(RUN_STATE_INMIGRATE) ||
        runstate_check(RUN_STATE_RESTORE_VM)) {
        return;
    }
    for (unsigned unit = 0; unit < 2; unit++) {
        uint32_t pending = s->recovery[unit].pending;

        s->recovery[unit].pending = 0;
        for (unsigned n = 0; n < 2; n++) {
            if (pending & (1u << n)) {
                smu_alarm(s, unit, 10, 18 + n, false);
            }
        }
    }
}

static void smu_schedule(TC4xSmuState *s)
{
    int64_t earliest = INT64_MAX;

    timer_del(s->timer);
    for (unsigned n = 0; n < 2; n++) {
        for (unsigned r = 0; r < 5; r++) {
            if (clock_is_enabled(s->fspb) && s->safe[n].pending_source[r] >= 0) {
                earliest = MIN(earliest, s->safe[n].pending_ns[r]);
            }
        }
        if (clock_is_enabled(s->fspb) && s->recovery[n].pending) {
            earliest = MIN(earliest, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
        }
        for (unsigned r = 0; r < 2; r++) {
            TC4xSmuTimer *t = &s->recovery[n].timer[r];
            uint64_t ticks, ns;

            if (!t->running || !clock_is_enabled(s->fback)) {
                continue;
            }
            ticks = ((s->safe[n].rtc >> 8) - t->counter) *
                    (uint64_t)smu_rt_divisor(&s->safe[n]) - t->phase + t->ticks;
            ns = clock_ticks_to_ns(s->fback, ticks);
            if (clock_ns_to_ticks(s->fback, ns) < ticks) {
                ns++;
            }
            if (ns < INT64_MAX - t->epoch) {
                earliest = MIN(earliest, MAX(t->epoch + ns,
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1));
            }
        }
    }
    if (earliest != INT64_MAX) {
        timer_mod(s->timer, earliest);
    }
}

static void smu_sync(TC4xSmuState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    smu_rt_sync(s);
    smu_rt_deliver(s);
    if (!clock_is_enabled(s->fspb)) {
        return;
    }
    for (unsigned n = 0; n < 2; n++) {
        TC4xSmuSafe *u = &s->safe[n];

        for (unsigned r = 0; r < 5; r++) {
            int source = u->pending_source[r];

            if (source >= 0 && now >= u->pending_ns[r]) {
                if (s->level[source / 32] & (1u << (source % 32))) {
                    u->aex |= 1u << (aex_bit[r] + 16);
                }
                u->pending_source[r] = -1;
            }
        }
    }
}

static void smu_tick(void *opaque)
{
    smu_sync(opaque);
    smu_schedule(opaque);
}

static void smu_snapshot(TC4xSmuSafe *u)
{
    if (smu_started(u)) {
        for (unsigned i = 0; i < TC4X_SMU_GROUPS; i++) {
            u->group[i].debug = u->group[i].status;
        }
    }
}

static void smu_alarm(TC4xSmuState *s, unsigned unit, unsigned group,
                      unsigned bit, bool emulated)
{
    TC4xSmuSafe *u = &s->safe[unit];
    TC4xSmuGroup *g = &u->group[group];
    uint32_t mask = 1u << bit;
    unsigned code, requests = 0;
    bool executed = false;

    if ((g->status & mask) || (!emulated && !smu_started(u) &&
                             !(smu_start_mask(group) & mask))) {
        return;
    }
    g->status |= mask;
    smu_rt_event(s, unit, group, bit);
    code = smu_reaction(g, bit);
    if (getenv("TC49_DIAG") && s->diag_budget > 0) {
        CPUState *cs = current_cpu;

        s->diag_budget--;
        error_report("tc4x-smu: alarm unit%u SF%u.%u emu=%d started=%d "
                     "code=%u pc=0x%08x rtc=%08x", unit, group, bit,
                     (int)emulated, (int)smu_started(u), code,
                     cs ? cpu_env(cs)->PC : 0, u->rtc);
    }
    if (code >= 2 && code <= 4) {
        requests = (u->agc >> ((code - 2) * 4)) & 7;
    } else if (code == 5 || code == 13) {
        requests = 1u << (code == 5 ? 3 : 4);
    } else if (code == 6 || code == 14) {
        unsigned output = code == 14;
        unsigned shift = output * 16;
        TC4xSmuRecovery *r = &s->recovery[unit];

        r->reset_alarm = (r->reset_alarm & ~(0xffffu << shift)) |
                         ((group | (bit << 8)) << shift);
        smu_snapshot(u);
        qemu_irq_pulse(s->reset_request[unit * 2 + output]);
        executed = true;
    } else if (code == 7 || code == 15) {
        /* RCS0[17:13]/RCS1[23:19]: bit n-1 selects CPUn, n=1..5.
         * These reset reactions have no AEX gate. The latched SF status
         * still suppresses repeat processing until software clears it. */
        unsigned vector = (u->agc >> (code == 7 ? 13 : 19)) & 0x1f;

        if (vector) {
            smu_snapshot(u);
            for (unsigned n = 0; n < 5; n++) {
                if (vector & (1u << n)) {
                    qemu_irq_pulse(s->cpu_reset[n]);
                }
            }
            executed = true;
        }
    } else if (code == 9) {
        qemu_log_mask(LOG_UNIMP, "tc4x-smu: SAFE%u SF%u.%u reset reaction %u\n",
                      unit, group, bit, code);
    }
    for (unsigned r = 0; r < 5; r++) {
        uint32_t flag = 1u << aex_bit[r];

        if (!(requests & (1u << r))) {
            continue;
        }
        if (u->aex & flag) {
            u->aex |= flag << 16;
            continue;
        }
        u->aex |= flag;
        executed = true;
        if (r < 3) {
            qemu_irq_pulse(s->irq[unit * 3 + r]);
        } else {
            qemu_irq_pulse(s->nmi[unit * 2 + r - 3]);
        }
        if (s->level[group] & mask) {
            u->pending_source[r] = group * 32 + bit;
            u->pending_ns[r] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                              smu_cycle_ns(s);
        }
    }
    if (executed) {
        if ((u->count & 0xfff0) == 0xfff0) {
            u->count |= 1u << 31;
        } else {
            u->count += 0x10;
        }
    }
    if ((g->fsp[0] | g->fsp[1]) & mask) {
        qemu_log_mask(LOG_UNIMP, "tc4x-smu: SAFE%u SF%u.%u FSP reaction\n",
                      unit, group, bit);
    }
}

static void smu_scan(TC4xSmuState *s)
{
    if (!clock_is_enabled(s->fspb) || runstate_check(RUN_STATE_INMIGRATE) ||
        runstate_check(RUN_STATE_RESTORE_VM)) {
        return;
    }
    smu_rt_deliver(s);
    for (unsigned g = 0; g < TC4X_SMU_GROUPS; g++) {
        uint32_t bits = s->level[g];

        while (bits) {
            unsigned bit = ctz32(bits);

            bits &= bits - 1;
            smu_alarm(s, 0, g, bit, false);
            smu_alarm(s, 1, g, bit, false);
        }
    }
    smu_schedule(s);
}

static void smu_input(void *opaque, int n, int level)
{
    TC4xSmuState *s = opaque;
    uint32_t mask = 1u << (n % 32);
    bool old = s->level[n / 32] & mask;

    smu_sync(s);
    s->level[n / 32] = (s->level[n / 32] & ~mask) | (level ? mask : 0);
    if (level && !old && clock_is_enabled(s->fspb) &&
        !runstate_check(RUN_STATE_INMIGRATE) &&
        !runstate_check(RUN_STATE_RESTORE_VM)) {
        smu_alarm(s, 0, n / 32, n % 32, false);
        smu_alarm(s, 1, n / 32, n % 32, false);
    }
    if (!level) {
        for (unsigned u = 0; u < 2; u++) {
            for (unsigned r = 0; r < 5; r++) {
                if (s->safe[u].pending_source[r] == n) {
                    s->safe[u].pending_source[r] = -1;
                }
            }
        }
    }
    smu_schedule(s);
}

static void smu_pulse_input(void *opaque, int n, int level)
{
    TC4xSmuState *s = opaque;

    if (!level) {
        return;
    }
    smu_sync(s);
    /* A functional event has no held level. In non-icount TCG, host time
     * can advance by more than a peripheral cycle between the two calls
     * in qemu_irq_pulse(). Routing it through sf would spuriously set AEM. */
    if (clock_is_enabled(s->fspb) &&
        !runstate_check(RUN_STATE_INMIGRATE) &&
        !runstate_check(RUN_STATE_RESTORE_VM)) {
        smu_alarm(s, 0, n / 32, n % 32, false);
        smu_alarm(s, 1, n / 32, n % 32, false);
    }
    smu_schedule(s);
}

static void smu_command(TC4xSmuState *s, unsigned unit, uint32_t value)
{
    TC4xSmuSafe *u = &s->safe[unit];
    unsigned cmd = value & 15, arg = (value >> 4) & 15;
    bool ok = false;

    switch (cmd) {
    case 0:
        if (arg < 2 && !(u->state & (3u << (2 * arg))) &&
            (arg == 0 || (u->agc & (1u << 31)))) {
            u->state |= 1u << (2 * arg);
            smu_run_outputs(s);
            smu_scan(s);
            ok = true;
        }
        break;
    case 4:
        if (arg < 2 && (u->rtc & (1u << arg)) &&
            s->recovery[unit].timer[arg].running) {
            s->recovery[unit].timer[arg].running = false;
            u->sts &= ~RT_STATUS(arg);
            ok = true;
        }
        break;
    case 5:
        if (arg == 0) {
            u->sts |= ASCE;
            ok = true;
        }
        break;
    case 6:
        if (smu_started(u)) {
            smu_alarm(s, unit, 10, arg, false);
            ok = true;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-smu: SAFE%u command %x argument %x\n",
                      unit, cmd, arg);
        break;
    }
    u->sts = (u->sts & ~0x1ffu) | (value & 0xff) | (!ok << 8);
}

static uint32_t smu_read_word(TC4xSmuSafe *u, hwaddr reg)
{
    if (reg >= 0x80 && reg < 0x80 + TC4X_SMU_GROUPS * 0x24) {
        TC4xSmuGroup *g = &u->group[(reg - 0x80) / 0x24];
        unsigned r = (reg - 0x80) % 0x24;

        if (r < 0x10) {
            return g->con[r / 4];
        }
        if (r < 0x18) {
            return g->fsp[(r - 0x10) / 4];
        }
        return r == 0x18 ? g->status : r == 0x1c ? g->debug : g->critical;
    }
    if (reg >= 0x30 && reg < 0x40) {
        return u->rtac[(reg - 0x30) / 4];
    }
    switch (reg) {
    case 0x04: return u->sts;
    case 0x08: case 0x0c: return u->fsp[(reg - 8) / 4];
    case 0x10: return u->pes;
    case 0x14: return u->agc;
    case 0x18: return u->rtc;
    case 0x1c: return u->keys;
    case 0x20: return u->state;
    case 0x24: return u->pctl;
    case 0x28: return u->count;
    case 0x50: return u->aex;
    default: return 0;
    }
}

static uint64_t smu_read(void *opaque, hwaddr reg, unsigned size)
{
    TC4xSmuState *s = opaque;
    unsigned shift = (reg & 3) * 8;

    smu_sync(s);
    if ((reg % SAFE_STRIDE) / 4 == 0x58 / 4) {
        return (s->recovery[reg / SAFE_STRIDE].reset_alarm >> shift) &
               (UINT32_MAX >> (32 - size * 8));
    }
    return (smu_read_word(&s->safe[reg / SAFE_STRIDE],
                          (reg % SAFE_STRIDE) & ~3ULL) >> shift) &
           (UINT32_MAX >> (32 - size * 8));
}

static void smu_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    TC4xSmuState *s = opaque;
    unsigned unit = addr / SAFE_STRIDE;
    TC4xSmuSafe *u = &s->safe[unit];
    hwaddr reg = addr % SAFE_STRIDE;

    smu_sync(s);
    if (reg >= 0x80 && reg < 0x80 + TC4X_SMU_GROUPS * 0x24) {
        unsigned group = (reg - 0x80) / 0x24;
        TC4xSmuGroup *g = &u->group[group];
        unsigned r = (reg - 0x80) % 0x24;

        if (r == 0x18) {
            if (u->sts & ASCE) {
                uint32_t clear = value & ~s->level[group];

                /* Default START watchdog/RT alarms cannot be cleared. */
                if (!smu_started(u) && unit == 0) {
                    for (unsigned b = 0; b < 32; b++) {
                        if ((group == 8 && b < 7 && smu_reaction(g, b) == 5) ||
                            (group == 10 && (b == 18 || b == 19) &&
                             smu_reaction(g, b) == 6)) {
                            clear &= ~(1u << b);
                        }
                    }
                }
                g->status &= ~clear;
                u->sts &= ~ASCE;
            } else if (!smu_started(u)) {
                for (unsigned b = 0; b < 32; b++) {
                    if (value & (1u << b)) {
                        smu_alarm(s, unit, group, b, true);
                    }
                }
            }
        } else if (smu_unlocked(u)) {
            if (r < 0x10) {
                g->con[r / 4] = value;
            } else if (r < 0x18) {
                g->fsp[(r - 0x10) / 4] = value;
            } else if (r == 0x20) {
                g->critical = value;
            }
        }
    } else if (reg == 0) {
        smu_command(s, unit, value);
    } else if (reg == 4) {
        /* RTS tracks hardware; RTME is cleared by writing zero, not set by SW. */
        u->sts &= value | ~(RT_MISSED(0) | RT_MISSED(1));
        u->sts = (u->sts & ~0x33ffu) | (value & 0x33ff);
    } else if (reg == 0x1c) {
        if ((u->keys >> 8) != 0xff) {
            u->keys = value & 0xffff;
        }
    } else if (reg == 0x54) {
        u->aex &= ~value;
        for (unsigned r = 0; r < 5; r++) {
            if (value & (1u << aex_bit[r])) {
                u->pending_source[r] = -1;
            }
        }
    } else if (smu_unlocked(u)) {
        if (reg >= 0x30 && reg < 0x40) {
            u->rtac[(reg - 0x30) / 4] = value & 0x03ff03ff;
        } else {
            switch (reg) {
            case 0x08: case 0x0c:
                u->fsp[(reg - 8) / 4] = (value & 0xffc000ff) | 0x003fff00;
                break;
            case 0x10: u->pes = value & 0x000300ff; break;
            case 0x14: u->agc = value & AGC_MASK; break;
            case 0x18: {
                TC4xSmuRecovery *r = &s->recovery[unit];
                uint32_t next = value & 0xffffff1f;

                if (r->timer[0].running || r->timer[1].running) {
                    next = (next & 0xff) | (u->rtc & 0xffffff00);
                }
                for (unsigned n = 0; n < 2; n++) {
                    TC4xSmuTimer *t = &r->timer[n];

                    if (!(next & (1u << n))) {
                        t->running = false;
                        u->sts &= ~RT_STATUS(n);
                    }
                    if ((next ^ u->rtc) & 0x1c) {
                        /* A divider change starts a new prescaler cycle. */
                        t->phase = t->ticks = 0;
                        t->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                    }
                }
                u->rtc = next;
                break;
            }
            case 0x24: u->pctl = value & 0x000b000b; break;
            }
        }
    }
    smu_schedule(s);
}

static bool smu_accepts(void *opaque, hwaddr addr, unsigned size,
                        bool write, MemTxAttrs attrs)
{
    return !write || (size == 4 && !(addr & 3));
}

static const MemoryRegionOps smu_ops = {
    .read = smu_read, .write = smu_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4,
               .accepts = smu_accepts },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* Recovery timers must not age while the guest is not executing: the reset
 * default window is only ~328us, so a start-up pause would otherwise expire
 * it and turn every alarm into a reset before the guest can react. */
static void smu_vm_state(void *opaque, bool running, RunState state)
{
    TC4xSmuState *s = TC4X_SMU(opaque);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (running) {
        if (s->paused_ns) {
            int64_t delta = now - s->paused_ns;

            for (unsigned n = 0; n < 2; n++) {
                s->recovery[n].timer[0].epoch += delta;
                s->recovery[n].timer[1].epoch += delta;
            }
            if (getenv("TC49_DIAG")) {
                error_report("tc4x-smu: vm resume, skipped %lld ms of "
                             "non-guest time", (long long)(delta / 1000000));
            }
            s->paused_ns = 0;
        }
        smu_rt_deliver(s);
        smu_schedule(s);
    } else {
        smu_rt_sync(s);
        timer_del(s->timer);
        s->paused_ns = now;
    }
}

static void smu_clock_changed(void *opaque, ClockEvent event)
{
    TC4xSmuState *s = opaque;

    if (event == ClockPreUpdate) {
        smu_sync(s);
    } else {
        if (clock_is_enabled(s->fspb)) {
            int64_t deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + smu_cycle_ns(s);

            for (unsigned n = 0; n < 2; n++) {
                for (unsigned r = 0; r < 5; r++) {
                    s->safe[n].pending_ns[r] = deadline;
                }
            }
        }
        smu_scan(s);
        smu_schedule(s);
    }
}

static void smu_fback_changed(void *opaque, ClockEvent event)
{
    TC4xSmuState *s = opaque;

    if (event == ClockPreUpdate) {
        smu_rt_sync(s);
    } else {
        for (unsigned n = 0; n < 2; n++) {
            for (unsigned r = 0; r < 2; r++) {
                s->recovery[n].timer[r].epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                s->recovery[n].timer[r].ticks = 0;
            }
        }
        smu_rt_deliver(s);
        smu_schedule(s);
    }
}

static void smu_reset(DeviceState *dev)
{
    TC4xSmuState *s = TC4X_SMU(dev);
    TC4xSmuSafe *u = &s->safe[0];
    TC4xSmuSafe retained[2];
    uint32_t retained_level[TC4X_SMU_GROUPS];
    uint32_t reset_alarm[2];

    timer_del(s->timer);
    memcpy(retained, s->safe, sizeof(retained));
    memcpy(retained_level, s->level, sizeof(retained_level));
    for (unsigned n = 0; n < 2; n++) {
        reset_alarm[n] = s->recovery[n].reset_alarm;
    }
    memset(s->safe, 0, sizeof(s->safe));
    memset(s->recovery, 0, sizeof(s->recovery));
    if (!s->warm_reset) {
        memset(s->level, 0, sizeof(s->level));
    } else {
        /*
         * Alarm source levels survive the warm reset.  Resetting the sampled
         * levels while a WTU/SMU source remains high would make the next
         * unchanged input sample look like a second reset request.
         */
        memcpy(s->level, retained_level, sizeof(s->level));
    }
    s->diag_budget = getenv("TC49_DIAG") ? 300 : 0;
    for (unsigned n = 0; n < 2; n++) {
        s->safe[n].fsp[0] = s->safe[n].fsp[1] = 0x003fff00;
        s->safe[n].rtc = 0x003fff00 | (n == 0 ? 3 : 0);
        for (unsigned r = 0; r < 5; r++) {
            s->safe[n].pending_source[r] = -1;
        }
    }
    u->group[0].con[0] = u->group[0].con[2] = 1;
    u->group[1].con[0] = u->group[1].con[2] = 0x800;
    u->group[8].con[0] = u->group[8].con[2] = 0x7f;
    u->group[10].con[1] = u->group[10].con[2] = 0xc0000;
    u->group[10].fsp[0] = 0xc0000;
    u->rtac[0] = 0x00280008;
    u->rtac[1] = 0x00c80048;
    u->rtac[2] = 0x00880068;
    u->rtac[3] = 0x00a800a8;
    if (s->warm_reset) {
        /* PowerOn-domain fields survive system/application reset. */
        for (unsigned n = 0; n < 2; n++) {
            memcpy(s->safe[n].fsp, retained[n].fsp, sizeof(retained[n].fsp));
            s->safe[n].state = retained[n].state;
            s->safe[n].pctl = retained[n].pctl;
            s->safe[n].count = retained[n].count;
            s->recovery[n].reset_alarm = reset_alarm[n];
            for (unsigned g = 0; g < TC4X_SMU_GROUPS; g++) {
                s->safe[n].group[g].debug = retained[n].group[g].debug;
            }
        }
    }
    smu_run_outputs(s);
}

static void smu_warm_reset(void *opaque, int n, int level)
{
    TC4X_SMU(opaque)->warm_reset = !!level;
}

static int smu_pre_save(void *opaque)
{
    smu_sync(opaque);
    return 0;
}

static int smu_post_load(void *opaque, int version_id)
{
    TC4xSmuState *s = opaque;

    for (unsigned n = 0; n < 2; n++) {
        TC4xSmuSafe *u = &s->safe[n];
        TC4xSmuRecovery *recovery = &s->recovery[n];

        if ((u->state & ~5u) || (u->keys & ~0xffffu) ||
            (u->agc & ~AGC_MASK) || (u->aex & ~AEX_MASK) ||
            (u->sts & ~STS_MASK) || recovery->pending > 3 ||
            (recovery->reset_alarm & ~0x1f1f1f1fu)) {
            return -EINVAL;
        }
        for (unsigned r = 0; r < 2; r++) {
            TC4xSmuTimer *t = &recovery->timer[r];
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

            if (t->counter > 0xffffff || t->phase >= smu_rt_divisor(u) ||
                t->epoch < 0 || t->epoch > now ||
                (t->running && (!(u->rtc & (1u << r)) ||
                                t->counter > (u->rtc >> 8))) ||
                (clock_is_enabled(s->fback) && t->running &&
                 t->ticks > clock_ns_to_ticks(s->fback, now - t->epoch))) {
                return -EINVAL;
            }
            u->sts = (u->sts & ~RT_STATUS(r)) | (t->running ? RT_STATUS(r) : 0);
        }
        for (unsigned r = 0; r < 5; r++) {
            if (u->pending_source[r] < -1 ||
                u->pending_source[r] >= TC4X_SMU_GROUPS * 32 ||
                (u->pending_source[r] >= 0 &&
                 (u->pending_ns[r] < 0 || !(u->aex & (1u << aex_bit[r]))))) {
                return -EINVAL;
            }
        }
    }
    smu_run_outputs(s);
    /* IRQ/NMI pulses have already been captured by their destination. */
    smu_sync(s);
    smu_schedule(s);
    return 0;
}

static const VMStateDescription vmstate_smu_group = {
    .name = "tc4x-smu/group", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(con, TC4xSmuGroup, 4),
        VMSTATE_UINT32_ARRAY(fsp, TC4xSmuGroup, 2),
        VMSTATE_UINT32(status, TC4xSmuGroup),
        VMSTATE_UINT32(debug, TC4xSmuGroup),
        VMSTATE_UINT32(critical, TC4xSmuGroup),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_smu_safe = {
    .name = "tc4x-smu/safe", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(sts, TC4xSmuSafe),
        VMSTATE_UINT32_ARRAY(fsp, TC4xSmuSafe, 2),
        VMSTATE_UINT32(pes, TC4xSmuSafe),
        VMSTATE_UINT32(agc, TC4xSmuSafe),
        VMSTATE_UINT32(rtc, TC4xSmuSafe),
        VMSTATE_UINT32(keys, TC4xSmuSafe),
        VMSTATE_UINT32(state, TC4xSmuSafe),
        VMSTATE_UINT32(pctl, TC4xSmuSafe),
        VMSTATE_UINT32(count, TC4xSmuSafe),
        VMSTATE_UINT32_ARRAY(rtac, TC4xSmuSafe, 4),
        VMSTATE_UINT32(aex, TC4xSmuSafe),
        VMSTATE_INT32_ARRAY(pending_source, TC4xSmuSafe, 5),
        VMSTATE_INT64_ARRAY(pending_ns, TC4xSmuSafe, 5),
        VMSTATE_STRUCT_ARRAY(group, TC4xSmuSafe, TC4X_SMU_GROUPS, 1,
                             vmstate_smu_group, TC4xSmuGroup),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_smu_timer = {
    .name = "tc4x-smu/timer", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(running, TC4xSmuTimer),
        VMSTATE_UINT32(counter, TC4xSmuTimer),
        VMSTATE_UINT32(phase, TC4xSmuTimer),
        VMSTATE_UINT64(ticks, TC4xSmuTimer),
        VMSTATE_INT64(epoch, TC4xSmuTimer),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_smu_recovery_unit = {
    .name = "tc4x-smu/recovery-unit", .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(timer, TC4xSmuRecovery, 2, 1,
                             vmstate_smu_timer, TC4xSmuTimer),
        VMSTATE_UINT32(pending, TC4xSmuRecovery),
        VMSTATE_UINT32(reset_alarm, TC4xSmuRecovery),
        VMSTATE_END_OF_LIST()
    },
};

static bool smu_recovery_needed(void *opaque)
{
    return true;
}

static const VMStateDescription vmstate_smu_recovery = {
    .name = "tc4x-smu/recovery", .version_id = 1, .minimum_version_id = 1,
    .needed = smu_recovery_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fback, TC4xSmuState),
        VMSTATE_STRUCT_ARRAY(recovery, TC4xSmuState, 2, 1,
                             vmstate_smu_recovery_unit, TC4xSmuRecovery),
        VMSTATE_END_OF_LIST()
    },
};

static int smu_pre_load(void *opaque)
{
    TC4xSmuState *s = opaque;

    memset(s->recovery, 0, sizeof(s->recovery));
    s->warm_reset = false;
    return 0;
}

static bool smu_reset_input_needed(void *opaque)
{
    return TC4X_SMU(opaque)->warm_reset;
}

static const VMStateDescription vmstate_smu_reset_input = {
    .name = "tc4x-smu/reset-input", .version_id = 1, .minimum_version_id = 1,
    .needed = smu_reset_input_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(warm_reset, TC4xSmuState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_smu = {
    .name = TYPE_TC4X_SMU, .version_id = 1, .minimum_version_id = 1,
    .pre_save = smu_pre_save, .pre_load = smu_pre_load,
    .post_load = smu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fspb, TC4xSmuState),
        VMSTATE_UINT32_ARRAY(level, TC4xSmuState, TC4X_SMU_GROUPS),
        VMSTATE_STRUCT_ARRAY(safe, TC4xSmuState, 2, 1,
                             vmstate_smu_safe, TC4xSmuSafe),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const[]) {
        &vmstate_smu_recovery, &vmstate_smu_reset_input, NULL
    },
};

static void smu_init(Object *obj)
{
    TC4xSmuState *s = TC4X_SMU(obj);

    for (unsigned n = 0; n < 2; n++) {
        for (unsigned r = 0; r < 5; r++) {
            s->safe[n].pending_source[r] = -1;
        }
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, smu_tick, s);
    s->vm_change = qemu_add_vm_change_state_handler(smu_vm_state, s);
    s->fback = qdev_init_clock_in(DEVICE(s), "fback", smu_fback_changed, s,
                                 ClockPreUpdate | ClockUpdate);
    s->fspb = qdev_init_clock_in(DEVICE(s), "fspb", smu_clock_changed, s,
                                ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &smu_ops, s, TYPE_TC4X_SMU, 0xa00);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    qdev_init_gpio_in_named(DEVICE(s), smu_input, "sf", TC4X_SMU_GROUPS * 32);
    qdev_init_gpio_in_named(DEVICE(s), smu_pulse_input, "sf-pulse",
                           TC4X_SMU_GROUPS * 32);
    qdev_init_gpio_in_named(DEVICE(s), smu_warm_reset, "warm-reset", 1);
    qdev_init_gpio_out_named(DEVICE(s), s->irq, "irq", 6);
    qdev_init_gpio_out_named(DEVICE(s), s->nmi, "nmi", 4);
    qdev_init_gpio_out_named(DEVICE(s), s->run, "run", 4);
    qdev_init_gpio_out_named(DEVICE(s), s->reset_request, "reset", 4);
    qdev_init_gpio_out_named(DEVICE(s), s->cpu_reset, "cpu-reset", 5);
}

static void smu_finalize(Object *obj)
{
    TC4xSmuState *s = TC4X_SMU(obj);

    qemu_del_vm_change_state_handler(s->vm_change);
    timer_free(s->timer);
}

static void smu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_smu;
    device_class_set_legacy_reset(dc, smu_reset);
}

static const TypeInfo smu_info = {
    .name = TYPE_TC4X_SMU, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xSmuState), .instance_init = smu_init,
    .instance_finalize = smu_finalize, .class_init = smu_class_init,
};

static void smu_register_types(void)
{
    type_register_static(&smu_info);
}
type_init(smu_register_types)
