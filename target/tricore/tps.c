/*
 * TC1.8 temporal protection, non-virtualized execution.
 * TC1.8 volume 1 chapter 11, TC4Dx UM 4.3.9 and TPS CSFR descriptions.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/cpu-interrupt.h"
#include "exec/helper-proto.h"
#include "hw/core/qdev-clock.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"

#define TPS_TEXP 7u
#define TPS_TTRAP (1u << 16)
#define TPS_TPEND (1u << 17)
#define CORECON_TPROTEN (1u << 2)

bool tricore_tps_is_csfr(uint32_t reg)
{
    return !(reg & 3) && reg >= 0xe400 && reg <= 0xe40c;
}

static uint32_t tps_counter(TriCoreCPU *cpu, unsigned n, int64_t now)
{
    uint64_t elapsed = clock_is_enabled(cpu->fcpu) ?
        clock_ns_to_ticks(cpu->fcpu, MAX(0, now - cpu->tps_epoch[n])) : 0;

    return elapsed >= cpu->tps_count[n] ? 0 : cpu->tps_count[n] - elapsed;
}

static void tps_irq(TriCoreCPU *cpu)
{
    if ((cpu->env.SYSCON & CORECON_TPROTEN) &&
        (cpu->tps_con & TPS_TPEND) && !(cpu->tps_con & TPS_TTRAP)) {
        cpu_interrupt(CPU(cpu), CPU_INTERRUPT_TAE);
    } else {
        cpu_reset_interrupt(CPU(cpu), CPU_INTERRUPT_TAE);
    }
}

static void tps_sync(TriCoreCPU *cpu)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool expired = false;

    for (unsigned n = 0; n < 3; n++) {
        if (cpu->tps_count[n] && !tps_counter(cpu, n, now)) {
            cpu->tps_count[n] = 0;
            cpu->tps_con |= 1u << n;
            expired = true;
        }
    }
    if (expired && !(cpu->tps_con & TPS_TTRAP)) {
        cpu->tps_con |= TPS_TPEND;
    }
    tps_irq(cpu);
}

static void tps_schedule(TriCoreCPU *cpu)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t earliest = INT64_MAX;

    timer_del(cpu->tps_timer);
    if (!clock_is_enabled(cpu->fcpu)) {
        return;
    }
    for (unsigned n = 0; n < 3; n++) {
        uint64_t ns;

        if (!cpu->tps_count[n]) {
            continue;
        }
        ns = clock_ticks_to_ns(cpu->fcpu, cpu->tps_count[n]);
        if (clock_ns_to_ticks(cpu->fcpu, ns) < cpu->tps_count[n]) {
            ns++;
        }
        if (ns < INT64_MAX - cpu->tps_epoch[n]) {
            earliest = MIN(earliest, MAX(now + 1, cpu->tps_epoch[n] + ns));
        }
    }
    if (earliest != INT64_MAX) {
        timer_mod(cpu->tps_timer, earliest);
    }
}

static void tps_tick(void *opaque)
{
    TriCoreCPU *cpu = opaque;

    tps_sync(cpu);
    tps_schedule(cpu);
}

static void tps_clock_changed(void *opaque, ClockEvent event)
{
    TriCoreCPU *cpu = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (event == ClockPreUpdate) {
        tps_sync(cpu);
        for (unsigned n = 0; n < 3; n++) {
            cpu->tps_count[n] = tps_counter(cpu, n, now);
            cpu->tps_epoch[n] = now;
        }
    } else {
        tps_schedule(cpu);
    }
}

uint32_t tricore_tps_read(CPUTriCoreState *env, uint32_t reg)
{
    TriCoreCPU *cpu = env_archcpu(env);
    BQL_LOCK_GUARD();

    tps_sync(cpu);
    return reg == 0xe400 ? cpu->tps_con :
        tps_counter(cpu, (reg - 0xe404) / 4,
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

void tricore_tps_write(CPUTriCoreState *env, uint32_t reg, uint32_t value)
{
    TriCoreCPU *cpu = env_archcpu(env);
    BQL_LOCK_GUARD();

    tps_sync(cpu);
    if (reg == 0xe400) {
        /* Every write acknowledges TTRAP, but uncleared expiries re-pend. */
        cpu->tps_con &= ~TPS_TTRAP;
        if (cpu->tps_con & TPS_TEXP) {
            cpu->tps_con |= TPS_TPEND;
        }
    } else {
        unsigned n = (reg - 0xe404) / 4;

        cpu->tps_count[n] = value;
        cpu->tps_epoch[n] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        cpu->tps_con &= ~(1u << n);
    }
    tps_irq(cpu);
    tps_schedule(cpu);
}

void tricore_corecon_write(CPUTriCoreState *env, uint32_t value)
{
    TriCoreCPU *cpu = env_archcpu(env);
    BQL_LOCK_GUARD();

    tps_sync(cpu);
    env->SYSCON = value & 0x3001f;
    tps_irq(cpu);
}

bool tricore_tps_take(TriCoreCPU *cpu)
{
    BQL_LOCK_GUARD();

    if (!(cpu->env.SYSCON & CORECON_TPROTEN) ||
        !(cpu->tps_con & TPS_TPEND) || (cpu->tps_con & TPS_TTRAP)) {
        tps_irq(cpu);
        return false;
    }
    cpu->tps_con = (cpu->tps_con & ~TPS_TPEND) | TPS_TTRAP;
    tps_irq(cpu);
    return true;
}

uint32_t HELPER(tps_read)(CPUTriCoreState *env, uint32_t reg)
{
    return tricore_tps_read(env, reg);
}

void HELPER(tps_write)(CPUTriCoreState *env, uint32_t reg, uint32_t value)
{
    tricore_tps_write(env, reg, value);
}

void HELPER(corecon_write)(CPUTriCoreState *env, uint32_t value)
{
    tricore_corecon_write(env, value);
}

void tricore_tps_reset(TriCoreCPU *cpu)
{
    timer_del(cpu->tps_timer);
    cpu->tps_con = 0;
    memset(cpu->tps_count, 0, sizeof(cpu->tps_count));
    memset(cpu->tps_epoch, 0, sizeof(cpu->tps_epoch));
    cpu_reset_interrupt(CPU(cpu), CPU_INTERRUPT_TAE);
}

int tricore_tps_post_load(void *opaque, int version_id)
{
    TriCoreCPU *cpu = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (cpu->tps_con & ~(TPS_TEXP | TPS_TTRAP | TPS_TPEND)) {
        return -EINVAL;
    }
    for (unsigned n = 0; n < 3; n++) {
        if (cpu->tps_epoch[n] < 0 || cpu->tps_epoch[n] > now) {
            return -EINVAL;
        }
    }
    tps_sync(cpu);
    tps_schedule(cpu);
    return 0;
}

void tricore_tps_init(TriCoreCPU *cpu)
{
    cpu->tps_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tps_tick, cpu);
    cpu->fcpu = qdev_init_clock_in(DEVICE(cpu), "fcpu", tps_clock_changed, cpu,
                                   ClockPreUpdate | ClockUpdate);
}
