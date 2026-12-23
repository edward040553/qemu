#include "qemu/osdep.h"
#include "migration/vmstate.h"
#include "hw/core/clock.h"
#include "cpu.h"

static int tricore_cpu_pre_save(void *opaque)
{
    TriCoreCPU *cpu = opaque;

    /* Preserve the existing migration format and the visible PIPN bits. */
    cpu->env.ICR = tricore_cpu_icr_read(&cpu->env);
    return 0;
}

static int tricore_cpu_post_load(void *opaque, int version_id)
{
    TriCoreCPU *cpu = opaque;

    qatomic_set(&cpu->irq_priority, cpu->env.ICR & R_ICR_PIPN_MASK);
    tricore_cpu_apu_publish(&cpu->env);
    /* COMPAT is existing migrated architectural state; aliases are derived. */
    if (cpu->compat_changed) {
        cpu->compat_changed(cpu->compat_opaque);
    }
    if (!cpu->parent_obj.halted) {
        cpu_resume(CPU(cpu));
        qemu_cpu_kick(CPU(cpu));
    }
    return 0;
}

static bool tricore_mpu_needed(void *opaque)
{
    CPUTriCoreState *env = opaque;

    return tricore_has_feature(env, TRICORE_FEATURE_18);
}

static const VMStateDescription vmstate_tricore_mpu = {
    .name = "tricore-env/mpu",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = tricore_mpu_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(SYSCON, CPUTriCoreState),
        VMSTATE_UINT32(PPRS, CPUTriCoreState),
        VMSTATE_UINT32_ARRAY(mpu_dpr, CPUTriCoreState, 48),
        VMSTATE_UINT32_ARRAY(mpu_cpr, CPUTriCoreState, 32),
        VMSTATE_UINT32_ARRAY(mpu_cpxe, CPUTriCoreState, 8),
        VMSTATE_UINT32_ARRAY(mpu_dpre, CPUTriCoreState, 8),
        VMSTATE_UINT32_ARRAY(mpu_dpwe, CPUTriCoreState, 8),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_tricore_fault = {
    .name = "tricore-env/fault",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = tricore_mpu_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(DSTR, CPUTriCoreState),
        VMSTATE_UINT32(DATR, CPUTriCoreState),
        VMSTATE_UINT32(DEADD, CPUTriCoreState),
        VMSTATE_UINT32(PSTR, CPUTriCoreState),
        VMSTATE_END_OF_LIST()
    }
};

static int tricore_prot_post_load(void *opaque, int version_id)
{
    CPUTriCoreState *env = opaque;

    for (unsigned i = 0; i < ARRAY_SIZE(env->cpu_prot); i++) {
        if (env->cpu_prot[i] & ~(TRICORE_PROT_OWNER_MASK | 7)) {
            return -EINVAL;
        }
    }
    return 0;
}

static const VMStateDescription vmstate_tricore_prot = {
    .name = "tricore-env/local-prot",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = tricore_mpu_needed,
    .post_load = tricore_prot_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_SUB_ARRAY(cpu_prot, CPUTriCoreState, 0, 3),
        VMSTATE_UINT32(COMPAT, CPUTriCoreState),
        VMSTATE_UINT32(PMA0, CPUTriCoreState),
        VMSTATE_UINT32(PMA1, CPUTriCoreState),
        VMSTATE_UINT32(SMACON, CPUTriCoreState),
        VMSTATE_UINT32(DCON0, CPUTriCoreState),
        VMSTATE_UINT32(PCON0, CPUTriCoreState),
        VMSTATE_END_OF_LIST()
    },
};

static int tricore_sfr_apu_post_load(void *opaque, int version_id)
{
    CPUTriCoreState *env = opaque;

    if ((env->sfr_apu[4] | env->sfr_apu[5] |
         env->sfr_apu_shadow[4] | env->sfr_apu_shadow[5]) & ~0x00ff00ffU) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_tricore_sfr_apu = {
    .name = "tricore-env/sfr-apu",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = tricore_mpu_needed,
    .post_load = tricore_sfr_apu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(sfr_apu, CPUTriCoreState, 6),
        VMSTATE_UINT32_ARRAY(sfr_apu_shadow, CPUTriCoreState, 6),
        VMSTATE_END_OF_LIST()
    },
};

static int tc4x_stm_apu_post_load(void *opaque, int version_id)
{
    CPUTriCoreState *env = opaque;

    if ((env->cpu_prot[TRICORE_PROT_STMSE] & ~(TRICORE_PROT_OWNER_MASK | 7)) ||
        ((env->stm_apu[4] | env->stm_apu[5] |
          env->stm_apu_shadow[4] | env->stm_apu_shadow[5]) & ~0x00ff00ffU)) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_tc4x_stm_apu = {
    .name = "tricore-env/stm-apu",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = tricore_mpu_needed,
    .post_load = tc4x_stm_apu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_SUB_ARRAY(cpu_prot, CPUTriCoreState, TRICORE_PROT_STMSE, 1),
        VMSTATE_UINT32_ARRAY(stm_apu, CPUTriCoreState, 6),
        VMSTATE_UINT32_ARRAY(stm_apu_shadow, CPUTriCoreState, 6),
        VMSTATE_END_OF_LIST()
    },
};

static int tricore_integrity_post_load(void *opaque, int version_id)
{
    CPUTriCoreState *env = opaque;

    if ((env->PIETR | env->DIETR) & ~0x0ff1ffffu) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_tricore_integrity = {
    .name = "tricore-env/integrity",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = tricore_mpu_needed,
    .post_load = tricore_integrity_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(PIETR, CPUTriCoreState),
        VMSTATE_UINT32(PIEAR, CPUTriCoreState),
        VMSTATE_UINT32(DIETR, CPUTriCoreState),
        VMSTATE_UINT32(DIEAR, CPUTriCoreState),
        VMSTATE_END_OF_LIST()
    },
};

static int tricore_env_pre_load(void *opaque)
{
    CPUTriCoreState *env = opaque;

    /* Older streams do not contain the optional fault subsection. */
    env->DSTR = env->DATR = env->DEADD = env->PSTR = 0;
    env->PIETR = env->PIEAR = env->DIETR = env->DIEAR = 0;
    memset(env->cpu_prot, 0, sizeof(env->cpu_prot));
    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        env->COMPAT = UINT32_MAX;
        env->PMA0 = env->PMA1 = 0x300;
        env->SMACON = env->DCON0 = env->PCON0 = 0;
        tricore_cpu_apu_reset(env);
    }
    return 0;
}

static const VMStateDescription vmstate_tricore_env = {
    .name = "tricore-env",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = tricore_env_pre_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(gpr_a, CPUTriCoreState, 16),
        VMSTATE_UINT32_ARRAY(gpr_d, CPUTriCoreState, 16),
        VMSTATE_UINT32(PSW, CPUTriCoreState),
        VMSTATE_UINT32(PSW_USB_C, CPUTriCoreState),
        VMSTATE_UINT32(PSW_USB_V, CPUTriCoreState),
        VMSTATE_UINT32(PSW_USB_SV, CPUTriCoreState),
        VMSTATE_UINT32(PSW_USB_AV, CPUTriCoreState),
        VMSTATE_UINT32(PSW_USB_SAV, CPUTriCoreState),
        VMSTATE_UINT32(PC, CPUTriCoreState),
        VMSTATE_UINT32(PCXI, CPUTriCoreState),
        VMSTATE_UINT32(FCX, CPUTriCoreState),
        VMSTATE_UINT32(LCX, CPUTriCoreState),
        VMSTATE_UINT32(ICR, CPUTriCoreState),
        VMSTATE_UINT32(BIV, CPUTriCoreState),
        VMSTATE_UINT32(BTV, CPUTriCoreState),
        VMSTATE_UINT32(ISP, CPUTriCoreState),
        VMSTATE_UINT8(tin, CPUTriCoreState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_tricore_mpu,
        &vmstate_tricore_fault,
        &vmstate_tricore_integrity,
        &vmstate_tricore_prot,
        &vmstate_tricore_sfr_apu,
        &vmstate_tc4x_stm_apu,
        NULL
    }
};

static bool tricore_tps_needed(void *opaque)
{
    TriCoreCPU *cpu = opaque;

    return tricore_has_feature(&cpu->env, TRICORE_FEATURE_18);
}

static int tricore_cpu_pre_load(void *opaque)
{
    TriCoreCPU *cpu = opaque;

    cpu->nmi_level = false;
    tricore_tps_reset(opaque);
    return 0;
}

static const VMStateDescription vmstate_tricore_tps = {
    .name = "tricore-cpu/tps",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = tricore_tps_needed,
    .post_load = tricore_tps_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fcpu, TriCoreCPU),
        VMSTATE_UINT32(tps_con, TriCoreCPU),
        VMSTATE_UINT32_ARRAY(tps_count, TriCoreCPU, 3),
        VMSTATE_INT64_ARRAY(tps_epoch, TriCoreCPU, 3),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_tricore_nmi = {
    .name = "tricore-cpu/nmi",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = tricore_tps_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(nmi_level, TriCoreCPU),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_tricore_cpu = {
    .name = "tricore-cpu",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = tricore_cpu_pre_save,
    .pre_load = tricore_cpu_pre_load,
    .post_load = tricore_cpu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(parent_obj, TriCoreCPU, 0, vmstate_cpu_common, CPUState),
        VMSTATE_STRUCT(env, TriCoreCPU, 1, vmstate_tricore_env, CPUTriCoreState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_tricore_tps,
        &vmstate_tricore_nmi,
        NULL
    }
};
