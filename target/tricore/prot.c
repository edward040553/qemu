/* TC4 CPU-local protection, without virtualization. */
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "cpu.h"
#include "accel/tcg/getpc.h"
#include "exec/helper-proto.h"
#include "system/qtest.h"
#include "hw/core/irq.h"

static MemTxAttrs prot_initiator(MemTxAttrs attrs)
{
    /* Debugger and qtest physical transactions use the Cerberus data TAG.
     * Guest CPU and SDMA requests always supply explicit bus attributes. */
    /* The qtest socket can also be attached to a running TCG machine;
     * qtest_enabled() only identifies the qtest accelerator. */
    if (attrs.debug || (attrs.unspecified && qtest_driver())) {
        return (MemTxAttrs) { .requester_id = 28 };
    }
    return attrs;
}

bool tricore_is_cerberus(MemTxAttrs attrs)
{
    attrs = prot_initiator(attrs);
    return !attrs.unspecified && attrs.requester_id == 28;
}

MemTxAttrs tricore_cpu_transaction_attrs(CPUTriCoreState *env)
{
    if (!tricore_has_feature(env, TRICORE_FEATURE_18)) {
        return MEMTXATTRS_UNSPECIFIED;
    }
    /* pid[3:0] = VM + valid; pid[7:4] = PRS + valid. No virtualization:
     * VM1 is active, but VM-valid is clear (TC4Dx UM 3.1.2.2.3).
     * Application CPUs always drive secure_master = 0.
     * The safety data TAG is distinct from the normal data TAG. */
    return (MemTxAttrs) {
        .user = (env->PSW & MASK_PSW_IO) != (TRICORE_PRIV_SM << 10),
        .requester_id = 2 * env->CORE_ID + !!(env->PSW & MASK_PSW_S),
        .pid = 0x81 | (((env->PSW >> 12) & 3) << 4) |
                      (((env->PSW >> 15) & 1) << 6),
    };
}

static bool prot_owner(uint32_t prot, MemTxAttrs attrs)
{
    attrs = prot_initiator(attrs);
    if (!(prot & (1U << 30))) {
        return true;
    }
    return !attrs.unspecified && attrs.requester_id == extract32(prot, 24, 6) &&
           (!(prot & (1U << 19)) ||
            ((attrs.pid & 8) && (attrs.pid & 7) == extract32(prot, 16, 3))) &&
           (!(prot & (1U << 23)) ||
            ((attrs.pid & 0x80) && (attrs.pid >> 4 & 7) ==
                                   extract32(prot, 20, 3)));
}

bool tricore_prot_unlocked(uint32_t prot, MemTxAttrs attrs)
{
    return (prot & 7) <= 2 && prot_owner(prot, attrs);
}

bool tricore_prot_write(uint32_t *prot, uint32_t value, MemTxAttrs attrs)
{
    unsigned old = *prot & 7, next = value & 7;
    bool owner = prot_owner(*prot, attrs);
    bool secure;
    bool transition = false;

    attrs = prot_initiator(attrs);
    secure = !attrs.unspecified && attrs.secure;
    if ((!owner && !secure) || ((value & (1U << 31)) && !owner)) {
        return false;
    }
    if (value & 8) {
        if (owner) {
            switch (old) {
            case 0: transition = next >= 4; break;
            case 1: transition = next == 4; break;
            case 2: transition = next == 3; break;
            case 4: transition = next == 1 || next >= 6; break;
            case 5: transition = next == 2 || next >= 6; break;
            }
        }
        if (secure) {
            transition |= (old == 3 && (next == 2 || next == 5)) ||
                          (old == 5 && next == 4);
        }
        if (!transition) {
            return false;
        }
    }
    /* A rejected state change must not partially update the owner fields. */
    if (value & (1U << 31)) {
        *prot = (*prot & 7) | (value & TRICORE_PROT_OWNER_MASK);
    }
    if (value & 8) {
        *prot = (*prot & ~7U) | next;
    }
    return true;
}

int tricore_csfr_prot_index(uint32_t reg)
{
    switch (reg) {
    case 0x1030: case 0x8100: case 0x8104: case 0x9040: case 0x920c:
    case 0xfe20: case 0xfe24: case 0xfe28:
        return TRICORE_PROT_SFRE;
    case 0x900c: case 0x9400: case 0xfe14:
        return TRICORE_PROT_SFRSE;
    default:
        return -1;
    }
}

bool tricore_csfr_write_allowed(CPUTriCoreState *env, uint32_t reg,
                                MemTxAttrs attrs)
{
    int index = tricore_csfr_prot_index(reg);

    if (index < 0 || (reg == 0xfe14 && (env->COMPAT & 0x10))) {
        return true;
    }
    return tricore_prot_unlocked(env->cpu_prot[index], attrs);
}

void HELPER(csfr_prot_check)(CPUTriCoreState *env, uint32_t reg)
{
    if (!tricore_csfr_write_allowed(env, reg,
                                    tricore_cpu_transaction_attrs(env))) {
        tricore_raise_exception(env, TRAPC_INSN_ERR, TIN2_OPD, GETPC());
    }
}

uint32_t *tricore_protected_csfr(CPUTriCoreState *env, uint32_t reg)
{
    switch (reg) {
    case 0x8100: return &env->PMA0;
    case 0x8104: return &env->PMA1;
    case 0x900c: return &env->SMACON;
    case 0x9040: return &env->DCON0;
    case 0x920c: return &env->PCON0;
    case 0x9400: return &env->COMPAT;
    case 0xfe14: return &env->SYSCON;
    case 0xfe20: return &env->BIV;
    case 0xfe24: return &env->BTV;
    case 0xfe28: return &env->ISP;
    default: return NULL;
    }
}

uint32_t tricore_protected_csfr_value(uint32_t reg, uint32_t value)
{
    switch (reg) {
    case 0x8100: return value & 0x1bff;
    case 0x8104: return value & 0x2bff;
    case 0x900c: return value & (1U << 24);
    case 0x9400: return value | ~0x338U;
    default: return value;
    }
}

void tricore_compat_write(CPUTriCoreState *env, uint32_t value)
{
    TriCoreCPU *cpu = env_archcpu(env);

    env->COMPAT = tricore_protected_csfr_value(0x9400, value);
    if (cpu->compat_changed) {
        cpu->compat_changed(cpu->compat_opaque);
    }
}

void HELPER(compat_write)(CPUTriCoreState *env, uint32_t value)
{
    tricore_compat_write(env, value);
}

/* Writers hold BQL. Readers make one attempt, then use the normal path. */
void tricore_cpu_apu_publish(CPUTriCoreState *env)
{
    TriCoreCPU *cpu = env_archcpu(env);
    seqlock_write_begin(&cpu->apu_read_sequence);
    for (unsigned i = 0; i < 6; i++) {
        qatomic_set(&cpu->apu_read_snapshot[0][i], env->sfr_apu[i]);
        qatomic_set(&cpu->apu_read_snapshot[1][i], env->stm_apu[i]);
    }
    seqlock_write_end(&cpu->apu_read_sequence);
}

bool tricore_cpu_apu_read_fast(CPUTriCoreState *env, bool stm, MemTxAttrs attrs)
{
    TriCoreCPU *cpu = env_archcpu(env);
    unsigned sequence = seqlock_read_begin(&cpu->apu_read_sequence);
    uint32_t apu[6];
    for (unsigned i = 0; i < 6; i++) {
        apu[i] = qatomic_read(&cpu->apu_read_snapshot[stm][i]);
    }
    return !seqlock_read_retry(&cpu->apu_read_sequence, sequence) &&
           tricore_apu_allowed(apu, attrs, false);
}

bool tricore_cpu_apu_write_fast(CPUTriCoreState *env, bool stm, MemTxAttrs attrs)
{
    TriCoreCPU *cpu = env_archcpu(env);
    unsigned sequence = seqlock_read_begin(&cpu->apu_read_sequence);
    uint32_t apu[6];
    for (unsigned i = 0; i < 6; i++) {
        apu[i] = qatomic_read(&cpu->apu_read_snapshot[stm][i]);
    }
    return !seqlock_read_retry(&cpu->apu_read_sequence, sequence) &&
           tricore_apu_allowed(apu, attrs, true);
}

void tricore_cpu_apu_reset(CPUTriCoreState *env)
{
    static const uint32_t reset[] = {
        0x10000003, 0, UINT32_MAX, UINT32_MAX, 0x00ff00ff, 0x00ff00ff,
    };

    memcpy(env->sfr_apu, reset, sizeof(reset));
    memcpy(env->sfr_apu_shadow, reset, sizeof(reset));
    memcpy(env->stm_apu, reset, sizeof(reset));
    memcpy(env->stm_apu_shadow, reset, sizeof(reset));
    tricore_cpu_apu_publish(env);
}

void tricore_cpu_apu_commit(CPUTriCoreState *env, bool stm)
{
    memcpy(stm ? env->stm_apu : env->sfr_apu,
           stm ? env->stm_apu_shadow : env->sfr_apu_shadow, sizeof(env->sfr_apu));
    tricore_cpu_apu_publish(env);
}

uint32_t tricore_cpu_apu_read(CPUTriCoreState *env, bool stm,
                             unsigned reg, bool active)
{
    unsigned state = env->cpu_prot[stm ? TRICORE_PROT_STMSE : TRICORE_PROT_SFRSE] & 7;
    uint32_t *current = stm ? env->stm_apu : env->sfr_apu;
    uint32_t *shadow = stm ? env->stm_apu_shadow : env->sfr_apu_shadow;

    return (!active && state >= 1 && state <= 3) ?
           shadow[reg] : current[reg];
}

void tricore_cpu_apu_write(CPUTriCoreState *env, bool stm,
                           unsigned reg, uint32_t value)
{
    uint32_t *shadow = stm ? env->stm_apu_shadow : env->sfr_apu_shadow;

    shadow[reg] = value & (reg >= 4 ? 0x00ff00ff : UINT32_MAX);
    if (!(env->cpu_prot[stm ? TRICORE_PROT_STMSE : TRICORE_PROT_SFRSE] & 7)) {
        tricore_cpu_apu_commit(env, stm);
    }
}

bool tricore_apu_allowed(const uint32_t *apu, MemTxAttrs attrs, bool write)
{
    unsigned tag, index;
    unsigned shift = write ? 16 : 0;

    attrs = prot_initiator(attrs);
    tag = attrs.requester_id;
    index = (write ? 0 : 2) + (tag >> 5);

    if (attrs.unspecified || tag >= 64 ||
        !(apu[index] & (1U << (tag & 31)))) {
        return false;
    }
    if ((attrs.pid & 8) &&
        !(apu[4] & (1U << (shift + (attrs.pid & 7))))) {
        return false;
    }
    return !(attrs.pid & 0x80) ||
           (apu[5] & (1U << (shift + ((attrs.pid >> 4) & 7))));
}

bool tricore_cpu_apu_allowed(CPUTriCoreState *env, bool stm,
                             MemTxAttrs attrs, bool write)
{
    return tricore_apu_allowed(stm ? env->stm_apu : env->sfr_apu, attrs, write);
}

/* TC4Dx UM 4.3.1.15: first-error capture and software W0C. */
bool tricore_integrity_is_csfr(uint32_t reg)
{
    return reg == 0x9020 || reg == 0x9024 || reg == 0x9210 || reg == 0x9214;
}

uint32_t tricore_integrity_read(CPUTriCoreState *env, uint32_t reg)
{
    switch (reg) {
    case 0x9020: return env->DIEAR;
    case 0x9024: return env->DIETR;
    case 0x9210: return env->PIEAR;
    case 0x9214: return env->PIETR;
    default: g_assert_not_reached();
    }
}

void tricore_integrity_write(CPUTriCoreState *env, uint32_t reg, uint32_t value)
{
    /* Only IED is writable: zero releases the latch, one has no effect.
     * All captured information and both addresses remain hardware-owned. */
    if (!(value & 1)) {
        if (reg == 0x9024) {
            env->DIETR &= ~1u;
        } else if (reg == 0x9214) {
            env->PIETR &= ~1u;
        }
    }
}

void HELPER(integrity_write)(CPUTriCoreState *env, uint32_t reg, uint32_t value)
{
    tricore_integrity_write(env, reg, value);
}

void tricore_cpu_apu_violation(CPUTriCoreState *env, uint32_t address,
                                MemTxAttrs attrs, bool program)
{
    uint32_t *status = program ? &env->PIETR : &env->DIETR;
    uint32_t *fault_address = program ? &env->PIEAR : &env->DIEAR;

    if (!tricore_has_feature(env, TRICORE_FEATURE_18)) {
        return;
    }
    attrs = prot_initiator(attrs);
    if (!(*status & 1)) {
        *status = 0x3001 | ((attrs.requester_id & 63) << 5);
        if (attrs.pid & 8) {
            *status |= (attrs.pid & 15) << 24;
        }
        if (attrs.pid & 0x80) {
            *status |= ((attrs.pid >> 4) & 15) << 20;
        }
        *fault_address = address;
    }
    /* Capture suppression does not acknowledge the independent SMU alarm. */
    qemu_irq_pulse(env_archcpu(env)->apu_alarm);
}
