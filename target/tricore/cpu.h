/*
 *  TriCore emulation for qemu: main CPU struct.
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

#ifndef TRICORE_CPU_H
#define TRICORE_CPU_H

#include "cpu-qom.h"
#include "hw/core/registerfields.h"
#include "exec/cpu-common.h"
#include "exec/cpu-defs.h"
#include "qemu/cpu-float.h"
#include "qemu/seqlock.h"

#ifdef CONFIG_USER_ONLY
#error "TriCore does not support user mode emulation"
#endif

typedef struct TC4xIRState TC4xIRState;
struct tricore_boot_info;
typedef struct tricore_def_t tricore_def_t;

typedef struct CPUArchState {
    /* GPR Register */
    uint32_t gpr_a[16];
    uint32_t diagnostic_pointer_value, diagnostic_pointer_pdu;
    uint32_t diagnostic_pointer_stages[8];
    uint32_t gpr_d[16];
    /* Frequently accessed PSW_USB bits are stored separately for efficiency.
           This contains all the other bits.  Use psw_{read,write} to access
           the whole PSW.  */
    uint32_t PSW;
    /* PSW flag cache for faster execution */
    uint32_t PSW_USB_C;
    uint32_t PSW_USB_V; /* Only if bit 31 set, then flag is set  */
    uint32_t PSW_USB_SV; /* Only if bit 31 set, then flag is set  */
    uint32_t PSW_USB_AV; /* Only if bit 31 set, then flag is set. */
    uint32_t PSW_USB_SAV; /* Only if bit 31 set, then flag is set. */

#define R(ADDR, NAME, FEATURE) uint32_t NAME;
#define A(ADDR, NAME, FEATURE) uint32_t NAME;
#define E(ADDR, NAME, FEATURE) uint32_t NAME;
#include "csfr.h.inc"
#undef R
#undef A
#undef E

    /* TC1.8 native range comparators and eight protection sets. */
    uint32_t mpu_dpr[48];
    uint32_t mpu_cpr[32];
    uint32_t mpu_cpxe[8];
    uint32_t mpu_dpre[8];
    uint32_t mpu_dpwe[8];

    /* CPU-local PROTSFRE, PROTSFRSE, PROTRSTE, PROTSTMSE (Application Reset). */
    uint32_t cpu_prot[4];
    uint32_t sfr_apu[6];
    uint32_t sfr_apu_shadow[6];
    uint32_t stm_apu[6];
    uint32_t stm_apu_shadow[6];

    /* Floating Point Registers */
    float_status fp_status;

    /* Trap Information Number */
    uint8_t tin;

    /* Transient implicit CSA access, cleared at execution boundaries.
     * Never migrated: a context memory operation cannot span VM quiescence. */
    bool csa_access;

    /* Isolated host scheduling state; never an architectural register. */
    bool diagnostic_irq_rt_active;
    uint64_t diagnostic_irq_rt_sequence;

    /* Internal CPU feature flags.  */
    uint64_t features;
    int64_t diagnostic_slice_deadline;
    int32_t diagnostic_slice_steps;
    uint32_t diagnostic_timer_budget;
    uint32_t diagnostic_device_budget;
    int32_t diagnostic_slice_reload;
    int64_t diagnostic_slice_start;
    uint64_t diagnostic_guest_insns;
} CPUTriCoreState;

/**
 * TriCoreCPU:
 * @env: #CPUTriCoreState
 *
 * A TriCore CPU.
 */
struct ArchCPU {
    CPUState parent_obj;

    CPUTriCoreState env;

    TC4xIRState *ir;
    /* Older boards supply the physical ID and a priority/ack GPIO pair. */
    uint32_t core_id;
    qemu_irq irq_ack;
    bool core_id_skip_one;
    QemuSeqLock apu_read_sequence;
    uint32_t apu_read_snapshot[2][6];
    /* Router-owned input, separate from the TCG-cached ICR. Reconstructed
     * from ICR/IR on migration; do not reset an externally asserted pin. */
    uint32_t irq_priority;
    Clock *fcpu;
    QEMUTimer *tps_timer;
    uint32_t tps_con;
    uint32_t tps_count[3];
    int64_t tps_epoch[3];
    bool nmi_level;
    /* Derived from the TC4 core wrapper's migrated BOOTCON register. */
    bool boot_halted;
    /* Derived from SMM's migrated permanent Application Reset latch. */
    bool reset_held;
    /* Host reset handoff, armed only with all cores reset and stopped.
     * Not guest state: cleared on every reset, including snapshot load. */
    bool reset_clock_pending;
    bool reset_exec_trace_pending;
    /* Board topology, retained across CPU reset and reconstructed on load. */
    bool has_debug_memory;
    qemu_irq apu_alarm;
    void *register_apu_opaque;
    void (*register_apu_violation)(void *, uint32_t, MemTxAttrs);
    void *sri_opaque;
    bool (*sri_access)(void *, uint32_t, unsigned, unsigned, MemTxAttrs, bool);
    uint32_t sri_memory_base, sri_memory_size, sri_alias_mask;
    uint32_t sri_dspr_size[6];
    void *compat_opaque;
    void (*compat_changed)(void *);
};

typedef struct TriCoreCPUInfo {
    const char *name;
    const char *deprecation_note;
    void (*initfn)(Object *obj);
    void (*class_init)(ObjectClass *oc, const void *data);
} TriCoreCPUInfo;

struct TriCoreCPUClass {
    CPUClass parent_class;

    const TriCoreCPUInfo *info;

    DeviceRealize parent_realize;
    ResettablePhases parent_phases;
};

#define CPU_INTERRUPT_NMI CPU_INTERRUPT_TGT_EXT_0
#define CPU_INTERRUPT_DAE CPU_INTERRUPT_TGT_EXT_1
#define CPU_INTERRUPT_TAE CPU_INTERRUPT_TGT_EXT_2

hwaddr tricore_cpu_get_phys_addr_debug(CPUState *cpu, vaddr addr);
void tricore_cpu_dump_state(CPUState *cpu, FILE *f, int flags);

FIELD(PCXI, PCPN_13, 24, 8)
FIELD(PCXI, PCPN_161, 22, 8)
FIELD(PCXI, PIE_13, 23, 1)
FIELD(PCXI, PIE_161, 21, 1)
FIELD(PCXI, UL_13, 22, 1)
FIELD(PCXI, UL_161, 20, 1)
FIELD(PCXI, PCXS, 16, 4)
FIELD(PCXI, PCXO, 0, 16)
uint32_t pcxi_get_ul(CPUTriCoreState *env);
uint32_t pcxi_get_pie(CPUTriCoreState *env);
uint32_t pcxi_get_pcpn(CPUTriCoreState *env);
uint32_t pcxi_get_pcxs(CPUTriCoreState *env);
uint32_t pcxi_get_pcxo(CPUTriCoreState *env);
void pcxi_set_ul(CPUTriCoreState *env, uint32_t val);
void pcxi_set_pie(CPUTriCoreState *env, uint32_t val);
void pcxi_set_pcpn(CPUTriCoreState *env, uint32_t val);

FIELD(ICR, IE_161, 15, 1)
FIELD(ICR, IE_13, 8, 1)
FIELD(ICR, PIPN, 16, 8)
FIELD(ICR, CCPN, 0, 8)

uint32_t tricore_cpu_icr_read(CPUTriCoreState *env);
uint32_t icr_get_ie(CPUTriCoreState *env);
uint32_t icr_get_ccpn(CPUTriCoreState *env);
uint32_t icr_get_pipn(CPUTriCoreState *env);

void icr_set_ccpn(CPUTriCoreState *env, uint32_t val);
void icr_set_ie(CPUTriCoreState *env, uint32_t val);

#define MASK_PSW_USB 0xff000000
#define MASK_USB_C   0x80000000
#define MASK_USB_V   0x40000000
#define MASK_USB_SV  0x20000000
#define MASK_USB_AV  0x10000000
#define MASK_USB_SAV 0x08000000
#define MASK_PSW_PRS 0x00003000
#define MASK_PSW_IO  0x00000c00
#define MASK_PSW_IS  0x00000200
#define MASK_PSW_GW  0x00000100
#define MASK_PSW_CDE 0x00000080
#define MASK_PSW_CDC 0x0000007f
#define MASK_PSW_FPU_RM 0x3000000
#define MASK_PSW_S 0x00004000
#define MASK_PSW_IE 0x00000100
#define MASK_PSW_PRS2 0x00008000

#define MASK_SYSCON_PRO_TEN 0x2
#define MASK_SYSCON_FCD_SF  0x1
#define MASK_SYSCON_IS 0x4
#define MASK_CORECON_IS (1U << 3)
#define MASK_CORECON_TS (1U << 4)

#define MASK_CPUID_MOD     0xffff0000
#define MASK_CPUID_MOD_32B 0x0000ff00
#define MASK_CPUID_REV     0x000000ff

#define MASK_FCX_FCXS 0x000f0000
#define MASK_FCX_FCXO 0x0000ffff

#define MASK_LCX_LCXS 0x000f0000
#define MASK_LCX_LCX0 0x0000ffff

#define MASK_DBGSR_DE 0x1
#define MASK_DBGSR_HALT 0x6
#define MASK_DBGSR_SUSP 0x10
#define MASK_DBGSR_PREVSUSP 0x20
#define MASK_DBGSR_PEVT 0x40
#define MASK_DBGSR_EVTSRC 0x1f00

#define BITPOS_ICR_IE_1_3 8
#define BITPOS_ICR_IE_1_8 15
#define MASK_ICR_PIPN 0x00ff0000
#define MASK_ICR_IE_1_3 (1U << BITPOS_ICR_IE_1_3)
#define MASK_ICR_IE_1_8 (1U << BITPOS_ICR_IE_1_8)
#define MASK_ICR_CCPN 0x000000ff

#define MASK_BIV_VSS 0x00000001
#define MASK_BIV_BIV 0xFFFFFFFE

#define MASK_PSW_USB 0xff000000
#define MASK_USB_BIT31 0x80000000
#define MASK_USB_BIT30 0x40000000
#define MASK_USB_BIT29 0x20000000
#define MASK_USB_BIT28 0x10000000
#define MASK_USB_BIT27 0x08000000
#define MASK_USB_BIT26 0x04000000
#define MASK_USB_BIT25 0x02000000
#define MASK_USB_BIT24 0x01000000
#define MASK_PSW_PRS 0x00003000
#define MASK_PSW_IO 0x00000c00
#define MASK_PSW_IS 0x00000200
#define MASK_PSW_GW 0x00000100
#define MASK_PSW_CDE 0x00000080
#define MASK_PSW_CDC 0x0000007f
#define MASK_PSW_FPU_RM 0x3000000

#define MASK_SYSCON_PRO_TEN 0x2
#define MASK_SYSCON_FCD_SF 0x1

#define MASK_CPUID_MOD 0xffff0000
#define MASK_CPUID_MOD_32B 0x0000ff00
#define MASK_CPUID_REV 0x000000ff


#define MASK_FCX_FCXS 0x000f0000
#define MASK_FCX_FCXO 0x0000ffff

#define MASK_LCX_LCXS 0x000f0000
#define MASK_LCX_LCX0 0x0000ffff

#define MASK_DBGSR_DE 0x1
#define MASK_DBGSR_HALT 0x6
#define MASK_DBGSR_SUSP 0x10
#define MASK_DBGSR_PREVSUSP 0x20
#define MASK_DBGSR_PEVT 0x40
#define MASK_DBGSR_EVTSRC 0x1f00
#define TRICORE_HFLAG_KUU 0x3
#define TRICORE_HFLAG_UM0 0x00002 /* user mode-0 flag */
#define TRICORE_HFLAG_UM1 0x00001 /* user mode-1 flag */
#define TRICORE_HFLAG_SM 0x00000 /* kernel mode flag */

#define SIZE_OF_64BIT 0xFFFFFFFF

enum tricore_priv_levels {
    TRICORE_PRIV_UM0 = 0x0, /* user mode-0 flag */
    TRICORE_PRIV_UM1 = 0x1, /* user mode-1 flag */
    TRICORE_PRIV_SM  = 0x2, /* kernel mode flag */
};

enum tricore_features {
    TRICORE_FEATURE_13,
    TRICORE_FEATURE_131,
    TRICORE_FEATURE_16,
    TRICORE_FEATURE_161,
    TRICORE_FEATURE_162,
    TRICORE_FEATURE_18,
};

/* Instruction set architecture V1.1.  */
#define EF_TRICORE_V1_1 0x00000001
#define EF_EABI_TRICORE_V1_1 0x80000000

/* Instruction set architecture V1.2.  */
#define EF_TRICORE_V1_2 0x00000002
#define EF_EABI_TRICORE_V1_2 0x40000000

/* Instruction set architecture V1.3  */
#define EF_TRICORE_V1_3 0x00000004
#define EF_EABI_TRICORE_V1_3 0x20000000

/* Instruction set architecture V1.3.1  */

#define EF_TRICORE_V1_3_1 0x00000100
#define EF_EABI_TRICORE_V1_3_1 0x00800000

/* Instruction set architecture V1.6.  */

#define EF_TRICORE_V1_6 0x00000200
#define EF_EABI_TRICORE_V1_6 0x00400000

/* Instruction set architecture V1.6.1.  */

#define EF_TRICORE_V1_6_1 0x00000400
#define EF_EABI_TRICORE_V1_6_1 0x00200000

/* Instruction set architecture V1.6.2.  */

#define EF_TRICORE_V1_6_2 0x00000800
#define EF_EABI_TRICORE_V1_6_2 0x00100000

/* Instruction set architecture V1.8.  */

#define EF_TRICORE_V1_8 0x00001000
#define EF_EABI_TRICORE_V1_8 0x00080000

/* PCP co-processor.  */

#define EF_TRICORE_PCP 0x00000010
#define EF_EABI_TRICORE_PCP 0x01000000

/* PCP co-processor, version 2.  */

#define EF_TRICORE_PCP2 0x00000020
#define EF_EABI_TRICORE_PCP2 0x02000000

#define EF_TRICORE_CORE_MASK 0x00001f0f
#define EF_EABI_TRICORE_CORE_MASK 0xf0f80000

#define SEC_PCP 0x10000000

static inline int tricore_has_feature(CPUTriCoreState *env, int feature)
{
    return (env->features & (1ULL << feature)) != 0;
}

/* TriCore Traps Classes*/
enum {
    TRAPC_NONE     = -1,
    TRAPC_MMU      = 0,
    TRAPC_PROT     = 1,
    TRAPC_INSN_ERR = 2,
    TRAPC_CTX_MNG  = 3,
    TRAPC_SYSBUS   = 4,
    TRAPC_ASSERT   = 5,
    TRAPC_SYSCALL  = 6,
    TRAPC_NMI      = 7,
    TRAPC_IRQ      = 8
};

/* Class 0 TIN */
enum {
    TIN0_VAF = 0,
    TIN0_VAP = 1,
};

/* Class 1 TIN */
enum {
    TIN1_PRIV = 1,
    TIN1_MPR  = 2,
    TIN1_MPW  = 3,
    TIN1_MPX  = 4,
    TIN1_MPP  = 5,
    TIN1_MPN  = 6,
    TIN1_GRWP = 7,
};

/* Class 2 TIN */
enum {
    TIN2_IOPC = 1,
    TIN2_UOPC = 2,
    TIN2_OPD  = 3,
    TIN2_ALN  = 4,
    TIN2_MEM  = 5,
};

/* Class 3 TIN */
enum {
    TIN3_FCD  = 1,
    TIN3_CDO  = 2,
    TIN3_CDU  = 3,
    TIN3_FCU  = 4,
    TIN3_CSU  = 5,
    TIN3_CTYP = 6,
    TIN3_NEST = 7,
};

/* Class 4 TIN */
enum {
    TIN4_PSE = 1,
    TIN4_DSE = 2,
    TIN4_DAE = 3,
    TIN4_CAE = 4,
    TIN4_PIE = 5,
    TIN4_DIE = 6,
    TIN4_TAE = 7,
};

/* Class 5 TIN */
enum {
    TIN5_OVF  = 1,
    TIN5_SOVF = 2,
};

/* Class 6 TIN
 *
 * Is always TIN6_SYS
 */

/* Class 7 TIN */
enum {
    TIN7_NMI = 0,
};

#define EXCP_MMU TRAPC_MMU
#define EXCP_PROT TRAPC_PROT
#define EXCP_INSN_ERR TRAPC_INSN_ERR
#define EXCP_CTX_MNG TRAPC_CTX_MNG
#define EXCP_SYSBUS TRAPC_SYSBUS
#define EXCP_ASSERT TRAPC_ASSERT
#define EXCP_SYSCALL TRAPC_SYSCALL
#define EXCP_NMI TRAPC_NMI
#define EXCP_IRQ TRAPC_IRQ

extern uint8_t variant;

void tricore_task_exception_enter(CPUTriCoreState *env, uint32_t frame,
                                  unsigned exception, unsigned source);
void tricore_task_exception_return(CPUTriCoreState *env, uint32_t frame);
void tricore_diag_psw(CPUTriCoreState *env, uint32_t old, uint32_t next);
uint32_t psw_read(CPUTriCoreState *env);
void psw_write(CPUTriCoreState *env, uint32_t val);
extern bool tricore_tb_context_key;
void tricore_psw_tlb_flush(CPUTriCoreState *env);

enum {
    TRICORE_PROT_SFRE,
    TRICORE_PROT_SFRSE,
    TRICORE_PROT_RSTE,
    TRICORE_PROT_STMSE,
};
#define TRICORE_PROT_OWNER_MASK 0x7fff0000U
#define TRICORE_PSW_ATTR_MASK (MASK_PSW_IO | MASK_PSW_S | MASK_PSW_PRS | \
                             MASK_PSW_PRS2)
MemTxAttrs tricore_cpu_transaction_attrs(CPUTriCoreState *env);
bool tricore_sri_memory(CPUTriCoreState *env, uint32_t address);
void tricore_sri_tlb_flush(void);
bool tricore_sri_access_allowed(CPUTriCoreState *env, uint32_t address,
                                unsigned size, unsigned access, bool report);
void tricore_sri_check(CPUTriCoreState *env, uint32_t address, unsigned size,
                       unsigned access, uintptr_t retaddr);
bool tricore_is_cerberus(MemTxAttrs attrs);
bool tricore_prot_unlocked(uint32_t prot, MemTxAttrs attrs);
bool tricore_prot_write(uint32_t *prot, uint32_t value, MemTxAttrs attrs);
bool tricore_apu_allowed(const uint32_t *apu, MemTxAttrs attrs, bool write);
int tricore_csfr_prot_index(uint32_t reg);
bool tricore_csfr_write_allowed(CPUTriCoreState *env, uint32_t reg,
                                MemTxAttrs attrs);
uint32_t *tricore_protected_csfr(CPUTriCoreState *env, uint32_t reg);
uint32_t tricore_protected_csfr_value(uint32_t reg, uint32_t value);
void tricore_compat_write(CPUTriCoreState *env, uint32_t value);
void tricore_cpu_apu_publish(CPUTriCoreState *env);
bool tricore_cpu_apu_read_fast(CPUTriCoreState *env, bool stm,
                               MemTxAttrs attrs);
bool tricore_cpu_apu_write_fast(CPUTriCoreState *env, bool stm,
                                MemTxAttrs attrs);
void tricore_cpu_apu_reset(CPUTriCoreState *env);
void tricore_cpu_apu_commit(CPUTriCoreState *env, bool stm);
uint32_t tricore_cpu_apu_read(CPUTriCoreState *env, bool stm,
                             unsigned reg, bool active);
void tricore_cpu_apu_write(CPUTriCoreState *env, bool stm,
                           unsigned reg, uint32_t value);
bool tricore_cpu_apu_allowed(CPUTriCoreState *env, bool stm,
                             MemTxAttrs attrs, bool write);
int tricore_cpu_gdb_read_register(CPUState *cs, GByteArray *mem_buf, int n);
int tricore_cpu_gdb_write_register(CPUState *cs, uint8_t *mem_buf, int n);

void fpu_set_state(CPUTriCoreState *env);

#define MMU_USER_IDX 2

FIELD(TB_FLAGS, PRIV, 0, 2)
FIELD(TB_FLAGS, MPU, 2, 1)
FIELD(TB_FLAGS, GW, 3, 1)

enum {
    TRICORE_MPU_READ = 1,
    TRICORE_MPU_WRITE = 2,
    TRICORE_MPU_EXEC = 4,
};

bool tricore_mpu_is_csfr(uint32_t reg);
bool tricore_tps_is_csfr(uint32_t reg);
uint32_t tricore_tps_read(CPUTriCoreState *env, uint32_t reg);
void tricore_tps_write(CPUTriCoreState *env, uint32_t reg, uint32_t value);
void tricore_corecon_write(CPUTriCoreState *env, uint32_t value);
void tricore_tps_init(TriCoreCPU *cpu);
void tricore_tps_reset(TriCoreCPU *cpu);
bool tricore_tps_take(TriCoreCPU *cpu);
int tricore_tps_post_load(void *opaque, int version_id);
enum {
    TRICORE_DSTR_SRE = 1u << 0,
    TRICORE_DSTR_GAE = 1u << 1,
    TRICORE_DSTR_LBE = 1u << 2,
    TRICORE_DSTR_SDE = 1u << 16,
    TRICORE_DSTR_SCE = 1u << 17,
    TRICORE_DSTR_CAC = 1u << 18,
    TRICORE_DSTR_MPE = 1u << 19,
    TRICORE_DSTR_CLE = 1u << 20,
    TRICORE_DSTR_ALN = 1u << 24,
    TRICORE_PSTR_FRE = 1u << 0,
    TRICORE_PSTR_FBE = 1u << 2,
    TRICORE_PSTR_FPE = 1u << 12,
};
bool tricore_fault_is_csfr(uint32_t reg);
uint32_t tricore_fault_read(CPUTriCoreState *env, uint32_t reg);
void tricore_fault_write(CPUTriCoreState *env, uint32_t reg);
bool tricore_integrity_is_csfr(uint32_t reg);
uint32_t tricore_integrity_read(CPUTriCoreState *env, uint32_t reg);
void tricore_integrity_write(CPUTriCoreState *env, uint32_t reg, uint32_t value);
void tricore_cpu_apu_violation(CPUTriCoreState *env, uint32_t address,
                                MemTxAttrs attrs, bool program);
void tricore_record_data_fault(CPUTriCoreState *env, uint32_t address,
                               uint32_t cause);
void tricore_record_program_fault(CPUTriCoreState *env, uint32_t cause);
uint32_t tricore_mpu_read(CPUTriCoreState *env, uint32_t reg);
void tricore_mpu_write(CPUTriCoreState *env, uint32_t reg, uint32_t value);
unsigned tricore_mpu_violation(CPUTriCoreState *env, uint32_t address,
                               unsigned size, unsigned access);
void tricore_mpu_check(CPUTriCoreState *env, uint32_t address, unsigned size,
                       unsigned access, uintptr_t retaddr);
void tricore_data_check(CPUTriCoreState *env, uint32_t address, unsigned size,
                        unsigned align, unsigned access, uintptr_t retaddr);

void cpu_state_reset(CPUTriCoreState *s);
void tricore_tcg_init(void);
void tricore_translate_code(CPUState *cs, TranslationBlock *tb, int *max_insns,
                            vaddr pc, void *host_pc);
G_NORETURN void tricore_raise_exception(CPUTriCoreState *env, uint8_t tclass,
                                        uint8_t tin, uintptr_t pc);
bool tricore_io_recompile_hint(CPUState *cpu);
void tricore_boot_pretranslate(CPUState *cpu);
bool tricore_boot_pretranslate_safe(CPUState *cpu, vaddr pc);
bool tricore_legacy_interrupt(CPUState *cs, int request);
bool tricore_cpu_exec_interrupt(CPUState *cs, int interrupt_request);
void tricore_cpu_do_interrupt(CPUState *cs);
void tricore_check_interrupts(CPUTriCoreState *cs);
void tricore_save_context_upper(CPUTriCoreState *env, uint32_t ea,
                                uintptr_t retaddr);

void tricore_cpu_register(const TriCoreCPUInfo *info);

static inline void cpu_get_tb_cpu_state(CPUTriCoreState *env, vaddr *pc,
                                        uint64_t *cs_base, uint32_t *flags)
{
    uint32_t new_flags = 0;
    *pc = env->PC;
    *cs_base = 0;

    new_flags |= FIELD_DP32(new_flags, TB_FLAGS, PRIV,
            extract32(env->PSW, 10, 2));
    new_flags = FIELD_DP32(new_flags, TB_FLAGS, MPU,
                          tricore_has_feature(env, TRICORE_FEATURE_18) &&
                          (env->SYSCON & MASK_SYSCON_PRO_TEN));
    new_flags = FIELD_DP32(new_flags, TB_FLAGS, GW,
                          !!(env->PSW & MASK_PSW_GW));
    if (tricore_tb_context_key &&
        tricore_has_feature(env, TRICORE_FEATURE_18)) {
        /* PRIV already represents PSW.IO. Keep S and the full three-bit PRS
         * in their native, non-overlapping bits; normal translation flags
         * occupy bits 0..3. No guest state is changed by this cache key. */
        new_flags |= env->PSW & (MASK_PSW_S | MASK_PSW_PRS | MASK_PSW_PRS2);
    }
    *flags = new_flags;
}

#define CPU_RESOLVING_TYPE TYPE_TRICORE_CPU

/* helpers.c */

bool tricore_cpu_tlb_fill(CPUState *cs, vaddr address, int size,
                          MMUAccessType access_type, int mmu_idx, bool probe,
                          uintptr_t retaddr);

enum { EXCP_EXIT = 0x1000, EXCP_SEMIHOST, EXCP_UNALIGNED, EXCP_INV_ACCESS };

#define INSNOPCODE_DEBUG16 0xA000
#define GCC_VIRTIO_MARKERPCM2 0x6f69
#define GCC_VIRTIO_MARKERPCM4 0x765f
#define GCC_VIRTIO_MARKEREXITPCM2 0x0E60
#define GCC_VIRTIO_MARKEREXITPCM2_MASK 0x0FFF
#define SIZE_OF_BYTE 0x08
#define SIZE_OF_16BIT_WORD 0x10

#define __VIRTUAL_IO__
void tricore_vio_init(void);

void tricore_diagnostic_irq_rt_exit(CPUTriCoreState *env);
void tricore_diagnostic_irq_rt_enter(CPUTriCoreState *env);
void tricore_diagnostic_irq_request_begin(CPUTriCoreState *env, unsigned source);
void tricore_diagnostic_irq_request_end(CPUTriCoreState *env, unsigned source);
bool tricore_memtrace_pc(uint32_t pc);
void tricore_memtrace_irq(CPUTriCoreState *env, uint32_t pc, uint32_t source);
void tricore_diagnostic_irq_rt_boundary(CPUTriCoreState *env, bool entry);

#endif /* TRICORE_CPU_H */
