/*
 *  TriCore emulation for qemu: main translation routines.
 *
 *  Copyright (c) 2012-2014 Bastian Koppelmann C-Lab/University Paderborn
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "disas/capstone.h"
#include "hw/intc/tc4x_ir.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev.h"
#include "qapi/error.h"
#include "cpu.h"
#include "exec/cpu-interrupt.h"
#include "exec/translation-block.h"
#include "tcg/debug-assert.h"
#include "qemu/timer.h"
#include "accel/tcg/cpu-ops.h"
#include "cpu-qom.h"
#include "boot-failure-trace.h"
#include "system/cpu-timers.h"
#include "system/runstate.h"
#include "qemu/main-loop.h"

extern const VMStateDescription vmstate_tricore_cpu;


/* Isolated diagnostic: record before FCU conversion, never read guest RAM.
 * Buffer allocation is static, entries never wrap, and output is deferred
 * until process exit. No state is added to migration or CPU reset state. */
typedef struct BootFailureEntry {
    const char *event;
    int core, exception;
    int64_t host_ns, virtual_ns;
    uint32_t detail, pc, pcxi, fcx, lcx, btv, icr, psw, irq;
    uint32_t a10, a11, a15, d15, tin;
    bool csa;
} BootFailureEntry;

static BootFailureEntry boot_failure_entries[256];
static unsigned boot_failure_count;
static bool boot_failure_enabled;
static QemuMutex boot_failure_lock;

static void boot_failure_dump(void)
{
    qemu_mutex_lock(&boot_failure_lock);
    for (unsigned i = 0; i < boot_failure_count; i++) {
        BootFailureEntry *r = &boot_failure_entries[i];
        fprintf(stderr, "BOOTFAIL seq=%u event=%s host_ns=%" PRId64
                " virtual_ns=%" PRId64 " cpu=%d detail=%08x exception=%d tin=%u pc=%08x"
                " pcxi=%08x fcx=%08x lcx=%08x btv=%08x icr=%08x"
                " psw=%08x irq=%08x a10=%08x a11=%08x a15=%08x"
                " d15=%08x csa=%u\n",
                i, r->event, r->host_ns, r->virtual_ns, r->core, r->detail,
                r->exception, r->tin, r->pc, r->pcxi, r->fcx, r->lcx,
                r->btv, r->icr, r->psw, r->irq, r->a10, r->a11,
                r->a15, r->d15, r->csa);
    }
    fprintf(stderr, "BOOTFAILEND count=%u capacity=%zu\n",
            boot_failure_count, ARRAY_SIZE(boot_failure_entries));
    qemu_mutex_unlock(&boot_failure_lock);
}

void tricore_boot_failure_trace(CPUState *cs, const char *event,
                               uint32_t detail)
{
    static gsize initialized;
    if (g_once_init_enter(&initialized)) {
        const char *option = getenv("TC4X_BOOT_FAILURE_TRACE");
        boot_failure_enabled = option && !strcmp(option, "1");
        if (boot_failure_enabled) {
            qemu_mutex_init(&boot_failure_lock);
            atexit(boot_failure_dump);
        }
        g_once_init_leave(&initialized, 1);
    }
    if (!boot_failure_enabled ||
        qatomic_read(&boot_failure_count) >= ARRAY_SIZE(boot_failure_entries)) {
        return;
    }
    /*
     * Normal RTOS execution enters the syscall trap thousands of times per
     * second.  Keeping those entries fills the bounded boot history before a
     * late reset/stall can be diagnosed.  Preserve every reset, watchdog,
     * SMM and non-syscall exception event instead.
     */
    if (cs && !strcmp(event, "exception-entry") &&
        cs->exception_index == EXCP_SYSCALL) {
        return;
    }
    qemu_mutex_lock(&boot_failure_lock);
    if (boot_failure_count < ARRAY_SIZE(boot_failure_entries)) {
        unsigned index = boot_failure_count;
        BootFailureEntry *r = &boot_failure_entries[index];
        *r = (BootFailureEntry) {
            .event = event, .core = cs ? cs->cpu_index : -1,
            .host_ns = get_clock(), .virtual_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), .detail = detail,
            .exception = cs ? cs->exception_index : -1,
        };
        if (cs) {
            CPUTriCoreState *env = cpu_env(cs);
            r->pc = env->PC; r->pcxi = env->PCXI; r->fcx = env->FCX;
            r->lcx = env->LCX; r->btv = env->BTV; r->icr = env->ICR;
            r->psw = env->PSW; r->tin = env->tin; r->csa = env->csa_access;
            r->irq = qatomic_read(&cs->interrupt_request);
            r->a10 = env->gpr_a[10]; r->a11 = env->gpr_a[11];
            r->a15 = env->gpr_a[15]; r->d15 = env->gpr_d[15];
        }
        qatomic_set(&boot_failure_count, index + 1);
    }
    qemu_mutex_unlock(&boot_failure_lock);
}

static inline void set_feature(CPUTriCoreState *env, int feature)
{
    env->features |= 1ULL << feature;
}

static void tricore_disas_set_info(const CPUState *cpu, disassemble_info *info)
{
    CPUTriCoreState *env = cpu_env((CPUState *)cpu);

    info->endian = BFD_ENDIAN_LITTLE;
    info->cap_arch = CS_ARCH_TRICORE;
    info->cap_insn_unit = 4;
    info->cap_insn_split = 4;

    /*
     * Possible capstone bug: the isa levels are not additive.
     * Work around by settiing only one.
     * Note that TriCore 1.3.0 is the earliest we support.
     */
    if (tricore_has_feature(env, TRICORE_FEATURE_162)) {
        info->cap_mode = CS_MODE_TRICORE_162;
    } else if (tricore_has_feature(env, TRICORE_FEATURE_161)) {
        info->cap_mode = CS_MODE_TRICORE_161;
    } else if (tricore_has_feature(env, TRICORE_FEATURE_16)) {
        info->cap_mode = CS_MODE_TRICORE_160;
    } else if (tricore_has_feature(env, TRICORE_FEATURE_131)) {
        info->cap_mode = CS_MODE_TRICORE_131;
    } else if (tricore_has_feature(env, TRICORE_FEATURE_13)) {
        info->cap_mode = CS_MODE_TRICORE_130;
    } else {
        g_assert_not_reached();
    }
}

static const gchar *tricore_gdb_arch_name(CPUState *cs)
{
    if (tricore_has_feature(cpu_env(cs), TRICORE_FEATURE_18)) {
        return "TriCore:V1_8";
    }
    return "tricore";
}

static void tricore_cpu_set_pc(CPUState *cs, vaddr value)
{
    cpu_env(cs)->PC = value & ~1;
    tricore_boot_failure_trace(cs, "set-pc", value);
}

static vaddr tricore_cpu_get_pc(CPUState *cs)
{
    return cpu_env(cs)->PC;
}

static TCGTBCPUState tricore_get_tb_cpu_state(CPUState *cs)
{
    CPUTriCoreState *env = cpu_env(cs);
    TCGTBCPUState state = { 0 };

    cpu_get_tb_cpu_state(env, &state.pc, &state.cs_base, &state.flags);
    return state;
}

static void tricore_cpu_synchronize_from_tb(CPUState *cs,
                                            const TranslationBlock *tb)
{
    tcg_debug_assert(!tcg_cflags_has(cs, CF_PCREL));
    cpu_env(cs)->csa_access = false;
    cpu_env(cs)->PC = tb->pc;
}

static void tricore_restore_state_to_opc(CPUState *cs,
                                         const TranslationBlock *tb,
                                         const uint64_t *data)
{
    cpu_env(cs)->csa_access = false;
    cpu_env(cs)->PC = data[0];
}

static void diagnostic_exec_enter(CPUState *cs)
{
    static int64_t period = -1;
    static int steps = 64;
    CPUTriCoreState *env = cpu_env(cs);

    env->csa_access = false;
    if (period == -1) {
        const char *setting = getenv("TC4X_COOP_NS");
        period = setting ? MAX(g_ascii_strtoll(setting, NULL, 10), 1000) : 0;
        setting = getenv("TC4X_COOP_STEPS");
        steps = setting ? MAX(1, atoi(setting)) : 64;
    }
    if (period) {
        env->diagnostic_slice_start = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        env->diagnostic_slice_deadline = env->diagnostic_slice_start + period;
        env->diagnostic_slice_reload = steps;
        env->diagnostic_slice_steps = steps;
    }
}

static void diagnostic_exec_exit(CPUState *cs)
{
    static uint64_t hist[6][6], count[6], total[6], max_ns[6];
    static int64_t next_dump;
    CPUTriCoreState *env = cpu_env(cs);
    int64_t now, elapsed;
    unsigned i = cs->cpu_index, bucket;

    env->csa_access = false;
    if (!getenv("TC4X_COOP_STATS") || !env->diagnostic_slice_start || i >= 6) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    elapsed = now - env->diagnostic_slice_start;
    bucket = elapsed < 100000 ? 0 : elapsed < 250000 ? 1 :
             elapsed < 500000 ? 2 : elapsed < 1000000 ? 3 :
             elapsed < 5000000 ? 4 : 5;
    hist[i][bucket]++; count[i]++; total[i] += elapsed;
    max_ns[i] = MAX(max_ns[i], elapsed);
    if (now < next_dump) { return; }
    next_dump = now + 30000000000LL;
    for (i = 0; i < 6; i++) {
        fprintf(stderr, "DIAGNOSTIC quantum core=%u n=%" PRIu64
                " mean=%" PRIu64 " max=%" PRIu64 " hist=", i,
                count[i], count[i] ? total[i] / count[i] : 0, max_ns[i]);
        for (unsigned k = 0; k < 6; k++) {
            fprintf(stderr, "%" PRIu64 ",", hist[i][k]);
        }
        fprintf(stderr, "\n");
    }
}

static bool vcpu_pc_trace_enabled;
static int64_t vcpu_pc_trace_period = 100000000LL;
static int64_t vcpu_pc_trace_next[8];

static void __attribute__((constructor)) vcpu_pc_trace_init(void)
{
    const char *period;

    vcpu_pc_trace_enabled = getenv("TC4X_VCPU_PC_TRACE") != NULL;
    period = getenv("TC4X_VCPU_PC_TRACE_NS");
    if (period) {
        vcpu_pc_trace_period =
            MAX(g_ascii_strtoll(period, NULL, 0), 1000000LL);
    }
}

static void vcpu_pc_trace(CPUState *cs)
{
    CPUTriCoreState *env = cpu_env(cs);
    int64_t now;
    unsigned index = cs->cpu_index;

    if (!vcpu_pc_trace_enabled || index >= ARRAY_SIZE(vcpu_pc_trace_next)) {
        return;
    }
    now = g_get_monotonic_time() * 1000;
    if (now < vcpu_pc_trace_next[index]) {
        return;
    }
    vcpu_pc_trace_next[index] = now + vcpu_pc_trace_period;
    fprintf(stderr, "VCPUPCTRACE host_ns=%" PRId64 " virt_ns=%" PRId64
            " cpu=%u pc=%08x psw=%08x icr=%08x pcxi=%08x fcx=%08x"
            " lcx=%08x core_id=%08x insns=%" PRIu64 "\n",
            now, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), index, env->PC,
            env->PSW, env->ICR, env->PCXI, env->FCX, env->LCX,
            env->CORE_ID, env->diagnostic_guest_insns);
}

/* Physical CORE_ID value for a CPU.  TC39x derivatives number the cores
 * 0,2,3,4,5,6 - value 1 is skipped - and AUTOSAR OS deliveries for that
 * family rely on it (see the Vector Os_Hal_CoreGetId() 6->5 normalization).
 * Machines that model other derivatives keep the linear numbering. */
static uint32_t tricore_core_id_value(TriCoreCPU *cpu, unsigned cpu_index)
{
    if (cpu->core_id_skip_one && cpu_index > 0) {
        return cpu_index + 1;
    }
    return cpu_index;
}

static void tricore_cpu_reset_hold(Object *obj, ResetType type)
{
    CPUState *cs = CPU(obj);
    TriCoreCPUClass *tcc = TRICORE_CPU_GET_CLASS(obj);

    TriCoreCPU *cpu = TRICORE_CPU(obj);
    CPUTriCoreState *env = &cpu->env;

    tricore_boot_failure_trace(cs, "reset-before", type);
    if (getenv("TC49_DIAG")) {
        error_report("tc49-diag: cpu%d reset hold (type %d) from PC=0x%08x",
                     cs->cpu_index, (int)type, env->PC);
    }

    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        if (tcc->parent_phases.hold) {
            tcc->parent_phases.hold(obj, type);
        }
        /* Do not synthesize a firmware-specific stack or CSA chain. */
        memset(env, 0, offsetof(CPUTriCoreState, features));
        env->CORE_ID = tricore_core_id_value(cpu, cs->cpu_index);
        cpu_state_reset(env);
        tricore_tps_reset(cpu);
        cpu->nmi_level = false;
        cpu->boot_halted = cs->start_powered_off;
        qatomic_set(&cpu->reset_clock_pending, false);
        cpu->reset_exec_trace_pending = boot_failure_enabled;
        tricore_boot_failure_trace(cs, "reset-after", type);
        return;
    }

    if (tcc->parent_phases.hold) {
        tcc->parent_phases.hold(obj, type);
    }

    memset(env, 0, offsetof(CPUTriCoreState, features));
    cpu_state_reset(env);
    env->CORE_ID = cpu->core_id;
    if (cs->start_powered_off) {
        env->SYSCON |= 1u << 24;
    }
}

static bool tricore_cpu_has_work(CPUState *cs)
{
    TriCoreCPU *cpu = TRICORE_CPU(cs);
    CPUTriCoreState *env = &cpu->env;

    if (!tricore_has_feature(env, TRICORE_FEATURE_18)) {
        return !(env->SYSCON & (1u << 24)) &&
               cpu_test_interrupt(cs, CPU_INTERRUPT_HARD | CPU_INTERRUPT_NMI);
    }
    if (cpu->boot_halted || cpu->reset_held) {
        return false;
    }
    return cpu_test_interrupt(cs, CPU_INTERRUPT_HARD | CPU_INTERRUPT_NMI |
                                  CPU_INTERRUPT_DAE) ||
           cpu_test_interrupt(cs, CPU_INTERRUPT_TAE) ||
           (icr_get_ie(env) && FIELD_EX32(tricore_cpu_icr_read(env), ICR, PIPN) != 0);
}

static int tricore_cpu_mmu_index(CPUState *cs, bool ifetch)
{
    return 0;
}

static void tricore_cpu_finalizefn(Object *obj)
{
    timer_free(TRICORE_CPU(obj)->tps_timer);
}

static void tricore_cpu_realizefn(DeviceState *dev, Error **errp)
{
    CPUState *cs = CPU(dev);
    TriCoreCPU *cpu = TRICORE_CPU(dev);
    TriCoreCPUClass *tcc = TRICORE_CPU_GET_CLASS(dev);
    CPUTriCoreState *env = &cpu->env;
    Error *local_err = NULL;

    cpu_common_realize(cs, &local_err);
    if (local_err != NULL) {
        error_propagate(errp, local_err);
        return;
    }

    /* Some features automatically imply others */
    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        set_feature(env, TRICORE_FEATURE_162);
    }
    if (tricore_has_feature(env, TRICORE_FEATURE_162)) {
        set_feature(env, TRICORE_FEATURE_161);
    }

    if (tricore_has_feature(env, TRICORE_FEATURE_161)) {
        set_feature(env, TRICORE_FEATURE_16);
    }

    if (tricore_has_feature(env, TRICORE_FEATURE_16)) {
        set_feature(env, TRICORE_FEATURE_131);
    }
    if (tricore_has_feature(env, TRICORE_FEATURE_131)) {
        set_feature(env, TRICORE_FEATURE_13);
    }
    cpu_reset(cs);
    qemu_init_vcpu(cs);

    tcc->parent_realize(dev, errp);
}

uint32_t tricore_cpu_icr_read(CPUTriCoreState *env)
{
    TriCoreCPU *cpu = env_archcpu(env);

    if (!cpu->ir) {
        return env->ICR;
    }
    return (env->ICR & ~R_ICR_PIPN_MASK) | qatomic_read(&cpu->irq_priority);
}


static bool tricore_cpu_interrupt_ready(CPUState *cs, int request)
{
    CPUTriCoreState *env = &TRICORE_CPU(cs)->env;

    /* Only a masked normal IRQ can avoid BQL. Debug, reset, halt and
     * asynchronous traps always retain their normal processing path.
     * IE/CCPN are owned by this vCPU; the router publishes PIPN atomically.
     * Do not clear or acknowledge anything in this advisory check. */
    if (!tricore_has_feature(env, TRICORE_FEATURE_18) ||
        (request & ~CPU_INTERRUPT_HARD)) {
        return true;
    }
    return icr_get_ie(env) &&
           FIELD_EX32(tricore_cpu_icr_read(env), ICR, PIPN) >
           FIELD_EX32(env->ICR, ICR, CCPN);
}

static void tricore_cpu_set_irq(void *opaque, int irq, int level)
{
    TriCoreCPU *cpu = TRICORE_CPU(opaque);
    CPUState *cs = CPU(cpu);
    uint32_t priority = level && cpu->ir ? FIELD_EX32(cpu->ir->lwsr[cs->cpu_index],
                                          LWSR, PN) : level;

    if (!cpu->ir) {
        cpu->env.ICR = FIELD_DP32(cpu->env.ICR, ICR, PIPN, level);
    }

    /* ICR is a TCG global. An I/O-thread read/modify/write races with
     * MTCR, DISABLE, RESTORE and exception return. Publish only the
     * router-owned input here; the CPU samples it at interrupt entry. */
    qatomic_set(&cpu->irq_priority, priority << R_ICR_PIPN_SHIFT);
    if (level) {
        cpu_interrupt(cs, CPU_INTERRUPT_HARD);
    } else {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
    }
}

static void tricore_cpu_set_nmi(void* opaque, int irq, int level){
    TriCoreCPU *cpu = TRICORE_CPU(opaque);
    CPUState *cs = CPU(cpu);

    if (tricore_has_feature(&cpu->env, TRICORE_FEATURE_18)) {
        /* Latch a source event until trap entry. A falling input must not
         * discard a pending NMI, nor may a held input retrap every TB. */
        if (level && !cpu->nmi_level && !cpu->boot_halted && !cpu->reset_held) {
            tricore_boot_failure_trace(NULL, "nmi-edge", CPU(cpu)->cpu_index);
            cpu_interrupt(cs, CPU_INTERRUPT_NMI);
        }
        cpu->nmi_level = !!level;
        return;
    }
    if (level) {
        cpu_interrupt(cs, CPU_INTERRUPT_NMI);
    } else {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_NMI);
    }
}

static void tricore_cpu_initfn(Object *obj)
{
    TriCoreCPU *cpu      = TRICORE_CPU(obj);

    qdev_init_gpio_out_named(DEVICE(cpu), &cpu->irq_ack, "irq-ack", 1);
    tricore_tps_init(cpu);
    qdev_init_gpio_out_named(DEVICE(cpu), &cpu->apu_alarm, "apu-alarm", 1);
    qdev_init_gpio_in_named(DEVICE(cpu), tricore_cpu_set_irq, "tricore.irq", 1);
    qdev_init_gpio_in_named(DEVICE(cpu), tricore_cpu_set_nmi, "tricore.nmi", 1);
}

static ObjectClass *tricore_cpu_class_by_name(const char *cpu_model)
{
    ObjectClass *oc;
    char *typename;
    char **cpuname;
    const char *cpunamestr;

    cpuname = g_strsplit(cpu_model, ",", 1);
    cpunamestr = cpuname[0];
    typename = g_strdup_printf(TRICORE_CPU_TYPE_NAME("%s"), cpunamestr);
    oc = object_class_by_name(typename);
    g_strfreev(cpuname);
    g_free(typename);

    return oc;
}

static void tc1796_initfn(Object *obj)
{
    TriCoreCPU *cpu = TRICORE_CPU(obj);

    set_feature(&cpu->env, TRICORE_FEATURE_13);
}

static void tc1797_initfn(Object *obj)
{
    TriCoreCPU *cpu = TRICORE_CPU(obj);

    set_feature(&cpu->env, TRICORE_FEATURE_131);
}

static void tc2x_initfn(Object *obj)
{
    TriCoreCPU *cpu = TRICORE_CPU(obj);

    set_feature(&cpu->env, TRICORE_FEATURE_161);
}

static void tc3x_initfn(Object *obj)
{
    TriCoreCPU *cpu = TRICORE_CPU(obj);

    set_feature(&cpu->env, TRICORE_FEATURE_162);
}

static void tc4x_initfn(Object *obj)
{
    TriCoreCPU *cpu = TRICORE_CPU(obj);

    set_feature(&cpu->env, TRICORE_FEATURE_18);
}

static void tricore_cpu_do_transaction_failed(CPUState *cs, hwaddr physaddr,
                                       vaddr addr, unsigned size,
                                       MMUAccessType access_type,
                                       int mmu_idx, MemTxAttrs attrs,
                                       MemTxResult response,
                                       uintptr_t retaddr)
{
    CPUTriCoreState *env = cpu_env(cs);
    uint8_t tin = (access_type == MMU_INST_FETCH) ? TIN4_PSE : TIN4_DSE;

    qemu_log_mask(CPU_LOG_INT, "tricore: CPU%d bus error addr=%" HWADDR_PRIx
                  " size=%u access=%d response=%u\n",
                  cs->cpu_index, physaddr, size, access_type, response);
    if (tricore_has_feature(env, TRICORE_FEATURE_18) &&
        !env->csa_access && access_type == MMU_DATA_STORE &&
        (addr >> 28) != 0xd &&
        !(addr >= 0xc0100000u && addr < 0xd0000000u)) {
        /* External stores retire before their bus response is reported.
         * DATR inhibits further DAE requests until software clears it.
         * Local scratchpad decode/range errors remain synchronous.
         */
        if (!env->DATR) {
            env->DATR = (1u << 3) | ((env->PSW & MASK_PSW_S) ? 1u << 24 : 0);
            env->DEADD = addr;
            cpu_interrupt(cs, CPU_INTERRUPT_DAE);
        }
        return;
    }
    if (access_type == MMU_INST_FETCH) {
        tricore_record_program_fault(env, (addr >> 28) == 0xc ?
                                      TRICORE_PSTR_FRE : TRICORE_PSTR_FBE);
    } else {
        uint32_t cause = TRICORE_DSTR_LBE;

        if ((addr >> 28) == 0xd) {
            cause = TRICORE_DSTR_SRE;
        } else if (addr >= 0xc0100000u && addr < 0xd0000000u) {
            cause = TRICORE_DSTR_GAE;
        }
        tricore_record_data_fault(env, addr, cause);
    }
    tricore_raise_exception(env, TRAPC_SYSBUS, tin, retaddr);
}

#include "hw/core/sysemu-cpu-ops.h"

static int tricore_cpu_asidx_from_attrs(CPUState *cs, MemTxAttrs attrs)
{
    return (attrs.debug || attrs.space == 1) &&
           TRICORE_CPU(cs)->has_debug_memory ? 1 : 0;
}

static const struct SysemuCPUOps tricore_sysemu_ops = {
    .asidx_from_attrs = tricore_cpu_asidx_from_attrs,
    .has_work = tricore_cpu_has_work,
    .get_phys_addr_debug = tricore_cpu_get_phys_addr_debug,
};

static void tricore_diagnostic_exec_enter(CPUState *cpu)
{
    TriCoreCPU *boot_cpu = TRICORE_CPU(first_cpu);
    TriCoreCPU *core = TRICORE_CPU(cpu);

    /* Resume ticks before the first guest execution following a board reset.
     * Any ready core may perform the handoff, so debug stepping another core
     * cannot execute guest instructions with a suspended virtual clock. */
    if (qatomic_read(&boot_cpu->reset_clock_pending)) {
        bool acquired = !bql_locked();
        if (acquired) {
            bql_lock();
        }
        if (qatomic_xchg(&boot_cpu->reset_clock_pending, false)) {
            if (runstate_is_running()) {
                cpu_enable_ticks();
            }
            tricore_boot_failure_trace(cpu, "reset-exec-clock-on", 0);
        }
        if (acquired) {
            bql_unlock();
        }
    }
    if (core->reset_exec_trace_pending) {
        core->reset_exec_trace_pending = false;
        tricore_boot_failure_trace(cpu, "first-exec-after-reset", 0);
    }
    diagnostic_exec_enter(cpu);
    vcpu_pc_trace(cpu);
    tricore_diagnostic_irq_rt_enter(cpu_env(cpu));
}

static void tricore_diagnostic_exec_exit(CPUState *cpu)
{
    diagnostic_exec_exit(cpu);
    tricore_diagnostic_irq_rt_exit(cpu_env(cpu));
}

static const TCGCPUOps tricore_tcg_ops = {
    /*
     * The architecture provides explicit DSYNC barriers for inter-core
     * visibility. Do not add a host barrier around every ordinary load/store
     * when the same ordering is already requested by the guest instruction.
     */
    .guest_default_memory_order = 0,
    .mttcg_supported = true,
    .rr_skip_idle = true,
    .initialize = tricore_tcg_init,
    .cpu_exec_enter = tricore_diagnostic_exec_enter,
    .cpu_exec_exit = tricore_diagnostic_exec_exit,
    .translate_code = tricore_translate_code,
    .get_tb_cpu_state = tricore_get_tb_cpu_state,
    .synchronize_from_tb = tricore_cpu_synchronize_from_tb,
    .restore_state_to_opc = tricore_restore_state_to_opc,
    .mmu_index = tricore_cpu_mmu_index,
    .tlb_fill = tricore_cpu_tlb_fill,
    .pointer_wrap = cpu_pointer_wrap_uint32,
    .io_recompile_hint = tricore_io_recompile_hint,
    .boot_pretranslate = tricore_boot_pretranslate,
    .pretranslate_safe = tricore_boot_pretranslate_safe,
    .cpu_exec_interrupt_ready = tricore_cpu_interrupt_ready,
    .cpu_exec_interrupt = tricore_cpu_exec_interrupt,
    .cpu_exec_reset = cpu_reset,
    .do_interrupt = tricore_cpu_do_interrupt,
    .do_transaction_failed = tricore_cpu_do_transaction_failed,
};

static const Property tricore_properties[] = {
    DEFINE_PROP_UINT32("core-id", TriCoreCPU, core_id, 0),
};

static const Property tc4x_properties[] = {
    DEFINE_PROP_LINK("ir", TriCoreCPU, ir, TYPE_TC4X_IR, TC4xIRState *),
    DEFINE_PROP_BOOL("tricore-core-id-skip-one", TriCoreCPU,
                     core_id_skip_one, false),
};

static void tricore_cpu_class_init(ObjectClass *c, const void *data)
{
    TriCoreCPUClass *mcc = TRICORE_CPU_CLASS(c);
    CPUClass *cc = CPU_CLASS(c);
    DeviceClass *dc = DEVICE_CLASS(c);
    ResettableClass *rc = RESETTABLE_CLASS(c);

    device_class_set_props(dc, tricore_properties);
    device_class_set_parent_realize(dc, tricore_cpu_realizefn,
                                    &mcc->parent_realize);
    resettable_class_set_parent_phases(rc, NULL, tricore_cpu_reset_hold, NULL,
                                       &mcc->parent_phases);
    cc->class_by_name = tricore_cpu_class_by_name;

    cc->gdb_read_register = tricore_cpu_gdb_read_register;
    cc->gdb_write_register = tricore_cpu_gdb_write_register;
    cc->gdb_num_core_regs = 44;
    cc->gdb_arch_name = tricore_gdb_arch_name;
    cc->disas_set_info = tricore_disas_set_info;

    cc->dump_state = tricore_cpu_dump_state;
    cc->set_pc = tricore_cpu_set_pc;
    cc->get_pc = tricore_cpu_get_pc;
    cc->max_as = 1;
    cc->sysemu_ops = &tricore_sysemu_ops;
    cc->tcg_ops = &tricore_tcg_ops;
    dc->vmsd = &vmstate_tricore_cpu;
}

static void tricore_cpu_instance_init(Object *obj)
{
    TriCoreCPUClass *acc = TRICORE_CPU_GET_CLASS(obj);

    acc->info->initfn(obj);
}

static void cpu_register_class_init(ObjectClass *oc, const void *data)
{
    TriCoreCPUClass *acc = TRICORE_CPU_CLASS(oc);
    CPUClass *cc = CPU_CLASS(acc);

    acc->info = data;
    if (acc->info->deprecation_note) {
        cc->deprecation_note = acc->info->deprecation_note;
    }
}

void tricore_cpu_register(const TriCoreCPUInfo *info)
{
    TypeInfo type_info = {
        .parent = TYPE_TRICORE_CPU,
        .instance_init = tricore_cpu_instance_init,
        .class_init = info->class_init ?: cpu_register_class_init,
        .class_data = info,
    };

    type_info.name = g_strdup_printf("%s-" TYPE_TRICORE_CPU, info->name);
    type_register_static(&type_info);
    g_free((void *)type_info.name);
}

static const TypeInfo tricore_cpu_type_info = {
    .name = TYPE_TRICORE_CPU,
    .parent = TYPE_CPU,
    .instance_size = sizeof(TriCoreCPU),
    .instance_align = __alignof__(TriCoreCPU),
    .instance_init = tricore_cpu_initfn,
    .instance_finalize = tricore_cpu_finalizefn,
    .abstract = true,
    .class_size = sizeof(TriCoreCPUClass),
    .class_init = tricore_cpu_class_init,
};

static void tricore_base_cpu_register_types(void)
{
    type_register_static(&tricore_cpu_type_info);
}

static void tricore_class_init(ObjectClass *oc, const void *data)
{
    TriCoreCPUClass *acc = TRICORE_CPU_CLASS(oc);
    CPUClass *cc = CPU_CLASS(oc);

    acc->info = data;
    if (acc->info->initfn == tc4x_initfn) {
        device_class_set_props(DEVICE_CLASS(oc), tc4x_properties);
    }
    cc->tcg_ops = &tricore_tcg_ops;
}

static const TriCoreCPUInfo tricore_cpus[] = {
    { .name = "tc1796", .initfn = tc1796_initfn, .class_init = tricore_class_init },
    { .name = "tc1797", .initfn = tc1797_initfn, .class_init = tricore_class_init },
    { .name = "tc27x", .initfn = tc2x_initfn, .class_init = tricore_class_init },
    { .name = "tc37x", .initfn = tc3x_initfn, .class_init = tricore_class_init },
    { .name = "tc4x", .initfn = tc4x_initfn, .class_init = tricore_class_init },
    { .name = "tc3x", .initfn = tc3x_initfn, .class_init = tricore_class_init },
    { .name = "tc2x", .initfn = tc2x_initfn, .class_init = tricore_class_init },
};

static void tricore_cpu_register_types(void)
{
    size_t i;

    for (i = 0; i < ARRAY_SIZE(tricore_cpus); ++i) {
        tricore_cpu_register(&tricore_cpus[i]);
    }
}

type_init(tricore_base_cpu_register_types)
type_init(tricore_cpu_register_types)
