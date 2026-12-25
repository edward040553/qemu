/*
 * TC397 interrupt entry for the experimental board model.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/cpu-interrupt.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-ldst.h"
#include "qemu/plugin.h"
#include "hw/core/irq.h"

bool tricore_legacy_interrupt(CPUState *cs, int interrupt_request)
{
    TriCoreCPU *cpu = TRICORE_CPU(cs);
    CPUTriCoreState *env = &cpu->env;
    uint32_t priority = FIELD_EX32(tricore_cpu_icr_read(env), ICR, PIPN);
    uint32_t old_fcx, ea, next_fcx, psw, old_ie, old_priority;
    uint64_t old_pc;

    if (interrupt_request & CPU_INTERRUPT_NMI) {
        tricore_raise_exception(env, TRAPC_NMI, TIN7_NMI, 0);
    }
    if (!(interrupt_request & CPU_INTERRUPT_HARD) ||
        !icr_get_ie(env) || priority <= icr_get_ccpn(env)) {
        return false;
    }

    old_fcx = env->FCX;
    if (!(old_fcx & 0xfffff)) {
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCU, 0);
    }
    old_pc = env->PC;
    old_ie = icr_get_ie(env);
    old_priority = icr_get_ccpn(env);
    ea = ((old_fcx & 0xf0000) << 12) | ((old_fcx & 0xffff) << 6);
    next_fcx = cpu_ldl_le_data(env, ea);
    tricore_save_context_upper(env, ea, 0);
    env->FCX = next_fcx;
    env->PCXI = old_fcx & 0xfffff;
    pcxi_set_ul(env, 1);
    pcxi_set_pie(env, old_ie);
    pcxi_set_pcpn(env, old_priority);
    env->gpr_a[11] = old_pc;

    psw = psw_read(env);
    if (!(psw & MASK_PSW_IS)) {
        env->gpr_a[10] = env->ISP;
    }
    psw &= ~(MASK_PSW_IO | MASK_PSW_PRS | MASK_PSW_CDC | MASK_PSW_GW);
    psw |= MASK_PSW_IS | MASK_PSW_CDE | (TRICORE_PRIV_SM << 10);
    psw_write(env, psw);
    icr_set_ie(env, 0);
    icr_set_ccpn(env, priority);
    env->PC = (env->BIV & ~1u) | (priority << ((env->BIV & 1) ? 3 : 5));
    qemu_irq_pulse(cpu->irq_ack);
    qemu_plugin_vcpu_interrupt_cb(cs, old_pc);
    return true;
}
