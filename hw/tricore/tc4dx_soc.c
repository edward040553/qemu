/*
 * Infineon TC4Dx SoC System emulation.
 *
 * Copyright (c) 2026 Parthiban Nallathambi <parthiban@linumiz.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/loader.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev.h"
#include "hw/core/sysbus.h"
#include "hw/misc/unimp.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "system/address-spaces.h"
#include "net/net.h"

#include "hw/net/tc4x_leth.h"
#include "hw/tricore/tc4x_cpu.h"
#include "hw/tricore/tc4dx_soc.h"
#include "hw/tricore/tc4x_e52141.h"
#include "hw/tricore/tc4x_board.h"
#include "qom/object.h"

/* Public TC4Dx SRC service-request slots for ERAY0 and ERAY1. */
#define TC4DX_SRC_ERAY0_INT0 720
#define TC4DX_SRC_ERAY0_INT1 721
#define TC4DX_SRC_ERAY1_INT0 722
#define TC4DX_SRC_ERAY1_INT1 723
/* Generation-specific ERAY service-request table from the public TC4x
 * User Manual / IfxEray headers. */
/* Image-specific write forensics, isolated analysis build only. */
static uint64_t diagnostic_stack_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4DXSoCState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->cpus[0].dspr) + 0x1a9e8 + offset;
    uint64_t value = 0;
    for (unsigned i = 0; i < size; i++) { value |= (uint64_t)p[i] << (8 * i); }
    return value;
}

static void diagnostic_stack_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    TC4DXSoCState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->cpus[0].dspr) + 0x1a9e8;
    uint32_t before = ldl_le_p(p);
    for (unsigned i = 0; i < size; i++) { p[offset+i] = value >> (8*i); }
    memory_region_set_dirty(&s->cpus[0].dspr, 0x1a9e8 + offset, size);
    uint32_t after = ldl_le_p(p);
    if ((after == 0xdc4c || after == 0xdd44) && current_cpu) {
        CPUTriCoreState *env = cpu_env(current_cpu);
        fprintf(stderr,"STACKWATCH cpu=%u pc=%08x off=%" PRIx64 " size=%u write=%" PRIx64 " before=%08x after=%08x SP=%08x A15=%08x D0=%08x D15=%08x\n",
                current_cpu->cpu_index,env->PC,(uint64_t)offset,size,value,before,after,
                env->gpr_a[10],env->gpr_a[15],env->gpr_d[0],env->gpr_d[15]);
    }
}

static const MemoryRegionOps diagnostic_stack_ops = {
    .read=diagnostic_stack_read, .write=diagnostic_stack_write,
    .endianness=DEVICE_LITTLE_ENDIAN,
    .valid={.min_access_size=1,.max_access_size=4},
    .impl={.min_access_size=1,.max_access_size=4},
};

static const uint16_t tc4dx_eray_src[2][2] = {
    { TC4DX_SRC_ERAY0_INT0, TC4DX_SRC_ERAY0_INT1 },
    { TC4DX_SRC_ERAY1_INT0, TC4DX_SRC_ERAY1_INT1 },
};

/* TC4Z CBS IOSR (IfxCbs_reg.h / IfxCbs_regdef.h, offset 0x88).
 * No physical DAP/JTAG communication-mode tool is attached. CRSYNC,
 * CWSYNC, COM_SYNC, HOSTED and CHANNEL consequently remain zero. QEMU's
 * GDB stub is independent of that hardware interface. Only IOSR is mapped:
 * this does not implement the rest of Cerberus or an ETK calibration tool.
 */
static uint64_t tc4z_cbs_iosr_read(void *opaque, hwaddr offset, unsigned size)
{
    return 0;
}

static void tc4z_cbs_iosr_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    /* CW_ACK is a write-only acknowledge pulse. With no pending host write
     * it has no effect. Hardware status and reserved bits are not writable. */
}

static const MemoryRegionOps tc4z_cbs_iosr_ops = {
    .read = tc4z_cbs_iosr_read,
    .write = tc4z_cbs_iosr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void tc4dx_application_reset(void *opaque, int n, int level)
{
    TC4DXSoCState *s = opaque;

    if (!TC4DX_SOC_GET_CLASS(s)->tc4z) {
        return;
    }
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->clock),
                                       "application-reset", 0), level);
    for (unsigned i = 0; i < TC4DX_MAX_CPUS; i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->cpus[i].stm),
                                           "application-reset", 0), level);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->native_dma); i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->native_dma[i]),
                                           "application-reset", 0), level);
    }
    for (unsigned i = 0; i < s->num_ports; i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->native_port[i]),
                                           "application-reset", 0), level);
    }
}

static void tc4dx_peripheral_init_done(void *opaque, int n, int level)
{
    TC4DXSoCState *s = opaque;

    if (!TC4DX_SOC_GET_CLASS(s)->tc4z) {
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->lmu_cfg); i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->lmu_cfg[i]),
                                           "init-done", 0), level);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->native_can); i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->native_can[i]),
                                           "init-done", 0), level);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->qspi); i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->qspi[i]),
                                           "init-done", 0), level);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->i2c); i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->i2c[i]),
                                           "init-done", 0), level);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->native_dma); i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->native_dma[i]),
                                           "init-done", 0), level);
    }
    for (unsigned i = 0; i < s->num_ports; i++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->native_port[i]),
                                           "init-done", 0), level);
    }
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->clock),
                                       "init-done", 0), level);
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->smm),
                                       "init-done", 0), level);
}

static void tc4dx_dma_debug_input(void *opaque, int n, int level)
{
    TC4DXSoCState *s = opaque;

    if (!TC4DX_SOC_GET_CLASS(s)->tc4z) {
        return;
    }
    if (!n) {
        for (unsigned i = 0; i < TC4DX_MAX_CPUS; i++) {
            qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->cpus[i].stm),
                                               "debug-retention", 0), level);
        }
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->native_dma); i++) {
        DeviceState *dma = DEVICE(&s->native_dma[i]);

        if (n) {
            qemu_set_irq(qdev_get_gpio_in_named(dma, "me-ocds-enable", 0), level);
            qemu_set_irq(qdev_get_gpio_in_named(dma, "time-ocds-enable", 0), level);
        } else {
            qemu_set_irq(qdev_get_gpio_in_named(dma, "debug-retention", 0), level);
        }
    }
}

static void tc4dx_permanent_reset(void *opaque, int n, int level)
{
    TC4DXSoCState *s = opaque;

    if (TC4DX_SOC_GET_CLASS(s)->tc4z) {
        for (unsigned i = 0; i < TC4DX_MAX_CPUS; i++) {
            tc4x_cpu_set_reset_hold(&s->cpus[i], !!level);
        }
    }
}

/* The bus slave owns its violation record, independently of the initiator. */
static void tc4dx_cpu_register_violation(void *opaque, uint32_t address,
                                         MemTxAttrs attrs)
{
    TC4DXSoCState *s = opaque;
    unsigned core = (address - 0xf8800000u) / 0x40000;

    g_assert(core < TC4DX_MAX_CPUS);
    tricore_cpu_apu_violation(&s->cpus[core].tricore->env, address, attrs, true);
}

static void tc4dx_reset_group(void *opaque, int group, int level)
{
    TC4DXSoCState *s = opaque;

    if (!TC4DX_SOC_GET_CLASS(s)->tc4z) {
        return;
    }
    /* Each module applies its own RST_CTRLA.GRSTEN mask. CPUs never belong
     * to these groups. Other peripheral families are not connected yet. */
    for (unsigned n = 0; n < 8; n++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->qspi[n]),
                                           "reset-group", group), level);
    }
    qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->egtm),
                                       "reset-group", group), level);
    for (unsigned n = 0; n < TC4DX_MAX_MCAN; n++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->native_can[n]),
                                           "reset-group", group), level);
    }
    for (unsigned n = 0; n < ARRAY_SIZE(s->i2c); n++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->i2c[n]),
                                           "reset-group", group), level);
    }
    for (unsigned n = 0; n < s->num_ports; n++) {
        qemu_set_irq(qdev_get_gpio_in_named(DEVICE(&s->native_port[n]),
                                           "reset-group", group), level);
    }
}

static bool tc4dx_sri_access(void *opaque, uint32_t address, unsigned size,
                              unsigned access, MemTxAttrs attrs, bool report)
{
    TC4DXSoCState *s = opaque;
    uint64_t current = address;
    uint64_t end = current + size;

    /* DLMU comparison ignores bit29, while windows retain the request alias.
     * Writes and instruction fetch retain their existing behavior for now. */
    if ((access & TRICORE_MPU_READ) &&
        (address & ~0x20000000u) >= 0x90000000u &&
        (address & ~0x20000000u) < 0x90300000u) {
        while (current < end) {
            uint32_t normalized = current & ~0x20000000u;
            unsigned bank = (normalized - 0x90000000u) / (512 * KiB);
            unsigned chunk;

            if (bank >= TC4DX_MAX_CPUS) {
                break;
            }
            chunk = MIN(end - current,
                        (uint64_t)((bank + 1) * 512 * KiB + 0x90000000u -
                                   normalized));
            if (!tc4x_cpu_dlmu_read_check(&s->cpus[bank], current, chunk,
                                          attrs, report)) {
                return false;
            }
            current += chunk;
        }
    }
    if ((access & TRICORE_MPU_READ) && (address >> 28) >= 2 &&
        (address >> 28) <= 7) {
        unsigned bank = 7 - (address >> 28);
        TC4xCPUState *target = &s->cpus[bank];

        /* This callback is only for CPU-originated execution. Own DSPR data
         * uses DMI, including its global address. System-bus IO callbacks do
         * not grant this bypass to a master merely presenting the CPU TAG. */
        if ((address & 0x0fffffffu) < target->dpsr_size &&
            !(attrs.requester_id < 12 && (attrs.requester_id >> 1) == bank) &&
            !tc4x_cpu_dspr_read_check(target, address, size, attrs, report)) {
            return false;
        }
    }
    return tc4x_lmu_memory_check(&s->lmu_memory, address, size,
                                 access, attrs, report);
}

/* TC49xN relocates the 0xF44x module block to 0xF00x and the EGTM/ADC AXI
 * windows from 0xF9xx/0xF5xx to 0xE9xx/0xE5xx. Everything else keeps the
 * TC4Zx addresses, so each mapping states both. */
typedef struct TC4DXPortDesc {
    uint8_t number, pads;
} TC4DXPortDesc;

static hwaddr tc4dx_variant_addr(const TC4DXSoCClass *sc, hwaddr tc4z,
                                 hwaddr tc49)
{
    return sc->tc49 ? tc49 : tc4z;
}

/* TC49xN flash/NVM support windows.
 *
 * The TC49xN CP drives its NVM stack through the DMU host command interface
 * (0xF8040000) and the per-bank PFRWB register files (0xF8410000..).  Only the
 * parts needed to let the customer Fee/Fls initialisation terminate are
 * modelled here: register images are RAM backed and the command interface
 * reports REQDONE while all bank-busy bits stay clear.  Real programming
 * timing, ECC handling and margin reads remain unimplemented.
 */
#define TC49_DMU_HCI_STATUS   0x04
#define TC49_DMU_HCI_ERR      0x10
#define TC49_DMU_HCI_CLRERR   0x14
#define TC49_DMU_REQDONE      (1u << 31)
/* DFLASH/PFLASH page-mode acknowledge bits polled by the Mem_17_Nvm write
 * flow after the enter-page-mode command sequence. */
#define TC49_DMU_DFPAGE       (1u << 24)
#define TC49_DMU_PFPAGE       (1u << 25)

static uint64_t tc49_dmu_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4DXSoCState *s = opaque;
    uint32_t value = s->tc49_dmu_regs[(offset & 0xffc) / 4];

    s->tc49_diag_dmu_reads++;

    if ((offset & ~3ULL) == TC49_DMU_HCI_STATUS) {
        value |= TC49_DMU_REQDONE | TC49_DMU_DFPAGE | TC49_DMU_PFPAGE;
    }
    return value >> ((offset & 3) * 8);
}

static void tc49_dmu_write(void *opaque, hwaddr offset, uint64_t raw,
                           unsigned size)
{
    TC4DXSoCState *s = opaque;
    hwaddr index = (offset & 0xffc) / 4;
    unsigned shift = (offset & 3) * 8;
    uint32_t lanes = size == 4 ? UINT32_MAX :
                     ((1U << (size * 8)) - 1) << shift;
    uint32_t value = (uint32_t)raw << shift;

    s->tc49_diag_dmu_writes++;
    if ((offset & ~3ULL) == TC49_DMU_HCI_CLRERR) {
        s->tc49_dmu_regs[TC49_DMU_HCI_ERR / 4] &= ~value;
        return;
    }
    s->tc49_dmu_regs[index] =
        (s->tc49_dmu_regs[index] & ~lanes) | (value & lanes);
}

static const MemoryRegionOps tc49_dmu_ops = {
    .read = tc49_dmu_read,
    .write = tc49_dmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* TC49xN NVM data window with access tracing. */
#define TC49_NVM_LOG_LIMIT 800

static uint64_t tc49_nvm_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4DXSoCState *s = opaque;
    uint64_t value = 0;

    s->tc49_diag_nvm_reads++;
    s->tc49_diag_nvm_last = offset;
    memcpy(&value, s->tc49_nvm_data + offset, size);
    if (qemu_loglevel_mask(LOG_UNIMP) &&
        s->tc49_nvm_logged < TC49_NVM_LOG_LIMIT) {
        s->tc49_nvm_logged++;
        qemu_log_mask(LOG_UNIMP, "tc49-nvm: read  off=0x%05x size=%u",
                      (unsigned)offset, size);
    }
    return value;
}

static void tc49_nvm_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    TC4DXSoCState *s = opaque;

    s->tc49_diag_nvm_writes++;
    memcpy(s->tc49_nvm_data + offset, &value, size);
    if (qemu_loglevel_mask(LOG_UNIMP) &&
        s->tc49_nvm_logged < TC49_NVM_LOG_LIMIT) {
        s->tc49_nvm_logged++;
        qemu_log_mask(LOG_UNIMP, "tc49-nvm: write off=0x%05x value=0x%08x",
                      (unsigned)offset, (unsigned)value);
    }
}

static const MemoryRegionOps tc49_nvm_ops = {
    .read = tc49_nvm_read,
    .write = tc49_nvm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* TC49xN catch-all peripheral window.
 *
 * Same behaviour as the plain unimplemented-device stub (reads return zero,
 * writes are dropped) but it counts the traffic and periodically reports the
 * accessing core together with its program counter.  Bring-up loops in the
 * customer MCAL poll single registers hundreds of thousands of times, and the
 * PC is what maps such a loop back to a source line through the linker map.
 */
#define TC49_SPARSE_BASE       0xF0000000ULL
#define TC49_SPARSE_SIZE       0x10000000ULL
#define TC49_SPARSE_LOG_LIMIT  131072

static void tc49_sparse_report(TC4DXSoCState *s, const char *op,
                               hwaddr offset, unsigned size, uint64_t value)
{
    CPUState *cs = current_cpu;
    CPUTriCoreState *env = cs ? cpu_env(cs) : NULL;
    char *key;
    uint64_t *count;
    int cpu = cs ? cs->cpu_index : -1;
    uint32_t pc = env ? env->PC : 0;

    if (!s->tc49_sparse_accesses) {
        s->tc49_sparse_accesses = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                         g_free, g_free);
    }
    key = g_strdup_printf("%s:%08x:%u:%d:%08x", op,
                          (unsigned)(TC49_SPARSE_BASE + offset), size, cpu, pc);
    count = g_hash_table_lookup(s->tc49_sparse_accesses, key);
    if (!count) {
        if (g_hash_table_size(s->tc49_sparse_accesses) >= TC49_SPARSE_LOG_LIMIT) {
            s->tc49_sparse_accesses_overflow++;
            g_free(key);
            return;
        }
        count = g_new0(uint64_t, 1);
        g_hash_table_insert(s->tc49_sparse_accesses, key, count);
    } else {
        g_free(key);
    }
    ++*count;
    if (*count == 1 || (*count <= 1048576 && !(*count & (*count - 1)))) {
        error_report("tc49-sparse: op=%s abs=0x%08x size=%u value=0x%08x "
                     "cpu=%d pc=0x%08x count=%llu",
                     op, (unsigned)(TC49_SPARSE_BASE + offset), size,
                     (unsigned)value, cpu, pc, (unsigned long long)*count);
    }
}

/* PMS registers the customer stand-by controller code polls.  Only the SCR
 * handshake and the register access FIFO status carry meaning; everything
 * else in the window keeps returning zero. */
#define TC49_PMS_WINDOW      0x249000
#define TC49_PMS_WINDOW_END  0x249400
#define TC49_PMS_REGACCSTAT  0x249024
#define TC49_PMS_SCR_CON0    0x2492d4
#define TC49_PMS_SCR_CON1    0x2492d8
#define TC49_PMS_SCR_STAT    0x2492dc
#define TC49_PMS_SCRSTREQ    (1u << 16)
#define TC49_PMS_SCRST       (1u << 12)

static bool tc49_pms_access(hwaddr offset)
{
    return offset >= TC49_PMS_WINDOW && offset < TC49_PMS_WINDOW_END;
}

static uint32_t tc49_pms_read(TC4DXSoCState *s, hwaddr offset)
{
    switch (offset & ~3u) {
    case TC49_PMS_REGACCSTAT:
        /* The register access FIFO is always drained. */
        return 1u << 1;
    case TC49_PMS_SCR_CON0:
        return s->tc49_pms_scr_con0;
    case TC49_PMS_SCR_CON1:
        return s->tc49_pms_scr_con1;
    case TC49_PMS_SCR_STAT:
        return s->tc49_pms_scr_stat;
    default:
        return 0;
    }
}

static void tc49_pms_write(TC4DXSoCState *s, hwaddr offset, uint64_t raw,
                           unsigned size)
{
    unsigned shift = 8 * (offset & 3);
    uint32_t lanes = size == 4 ? UINT32_MAX : ((1u << (size * 8)) - 1) << shift;
    uint32_t value = (uint32_t)raw << shift;

    switch (offset & ~3u) {
    case TC49_PMS_SCR_CON0:
        s->tc49_pms_scr_con0 =
            (s->tc49_pms_scr_con0 & ~lanes) | (value & lanes);
        break;
    case TC49_PMS_SCR_CON1:
        s->tc49_pms_scr_con1 =
            (s->tc49_pms_scr_con1 & ~lanes) | (value & lanes);
        if (s->tc49_pms_scr_con1 & TC49_PMS_SCRSTREQ) {
            s->tc49_pms_scr_stat |= TC49_PMS_SCRST;
        }
        break;
    case TC49_PMS_SCR_STAT:
        /* SCRST is cleared by writing zero to it. */
        s->tc49_pms_scr_stat =
            (s->tc49_pms_scr_stat & ~lanes & TC49_PMS_SCRST) |
            (value & lanes & TC49_PMS_SCRST);
        break;
    default:
        break;
    }
}

static uint64_t tc49_sparse_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4DXSoCState *s = opaque;
    ++s->tc49_diag_sparse_reads;

    if (tc49_pms_access(offset)) {
        return tc49_pms_read(s, offset) >> (8 * (offset & 3));
    }
    tc49_sparse_report(s, "read", offset, size, 0);
    return 0;
}

static void tc49_sparse_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    TC4DXSoCState *s = opaque;
    ++s->tc49_diag_sparse_writes;

    if (tc49_pms_access(offset)) {
        tc49_pms_write(s, offset, value, size);
        return;
    }
    tc49_sparse_report(s, "write", offset, size, value);
}

static const MemoryRegionOps tc49_sparse_ops = {
    .read = tc49_sparse_read,
    .write = tc49_sparse_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* TC49xN HSM host-bridge stub.
 *
 * The customer CP drives the CycurHSM host driver (ecy_hsm) whose very first
 * startup step waits for the HSM firmware to report "booted" and to enter its
 * core application.  Without an HSM model that wait always times out and the
 * RECP reset handler restarts the ECU, so the application never reaches the
 * Ethernet/DDS phase.
 *
 * The host/HSM handshake uses a fixed bridge area in the HSM internal RAM:
 * 10 host slots (0x40 bytes each) followed by 10 HSM slots (0x0C bytes each)
 * inside the last 768 bytes of the 0x3C000-byte HSM RAM window.  Flags use an
 * XOR scheme (HT2HSMF = host.d0 ^ hsm.d1), so the HSM acknowledges a request
 * by copying the host's data0 into its own data1.
 *
 * This stub plays the HSM side: it keeps the status word at "booted + core
 * application", acknowledges every host request, mirrors the host's event
 * acknowledgements, patches the response structures the HSM would fill in
 * (configuration and session open) and clears the general purpose service
 * requests that the HSM firmware would consume. Shared-port jobs complete
 * with NOT_SUPPORTED: this bridge does not implement cryptographic services.
 */
#define TC49_HSM_RAM_BASE       0x10000000ULL
#define TC49_HSM_BRIDGE_RAM_END 0x1003C000ULL
#define TC49_HSM_HOST_BRIDGE    0x1003BD00ULL
#define TC49_HSM_HSM_BRIDGE     0x1003BF80ULL
#define TC49_HSM_SLOTS          10
#define TC49_HSM_HOST_SLOT_SIZE 0x40
#define TC49_HSM_HSM_SLOT_SIZE  0x0c
#define TC49_HSM_HOST_D0        0x00
#define TC49_HSM_HSM_D1         0x00
#define TC49_HSM_HOST_D1        0x04
#define TC49_HSM_HSM_D0         0x04
#define TC49_HSM_HOST_REQ_DATA  0x08
#define TC49_HSM_HSM_STATUS     0x08
/* HSM to host status bits (ecy_hsm_service_basic.h). */
#define TC49_HSM2HTS_CONFIGURED (1u << 27)
#define TC49_HSM2HTS_CORE_APP   (1u << 28)
#define TC49_HSM2HTS_BOOTED     (1u << 31)
#define TC49_HSM2HTS_READY      (TC49_HSM2HTS_BOOTED | TC49_HSM2HTS_CORE_APP)
/*
 * INT_GPSRG6_SWC0/1 at 0xF00308A0/4 signal SRC_GPSR6SR0/1 at
 * 0xF00334E0/4. Source indices are relative to SRC base 0xF0032000.
 */
#define TC49_HSM_SRC_SWC0       1336
#define TC49_HSM_SRC_SWC1       1337
/* Host to HSM request bits (ecy_hsm_service_basic.h, TC4x layout). */
#define TC49_HT2HSMF_SESSION_OPEN  (1u << 26)
#define TC49_HT2HSMF_REQUEST       (1u << 25)
#define TC49_HT2HSMF_QUICK_ROUTE   (1u << 23)
#define TC49_HT2HSMF_CONFIGURE     (1u << 27)
#define TC49_HT2HSMF_SECDEBUG      (1u << 29)
#define TC49_HT2HSMF_CLOCK_CONFIG  (1u << 30)
#define TC49_HSM_POLL_PERIOD_NS   200000LL
/* CycurHSM shared bridge ABI; no cryptographic service is implemented. */
#define TC49_HSM_PORT_SIZE        16
#define TC49_HSM_PORT_COMPLETE    3
#define TC49_HSM_ERR_UNSUPPORTED  0x80001208u

/* The LMU is where the HSM shared structures live (bridgeConfiguration and
 * friends).  Accesses issued from a device have no SRI requester id, and the
 * SoC's SRI protection filter rejects those, so the window is written
 * directly through its backing RAM. */
#define TC49_LMU_CACHED_BASE 0x90400000u
#define TC49_LMU_ALIAS_BASE  0xB0400000u
#define TC49_LMU_SIZE        0x00500000u

static uint8_t *tc49_lmu_ptr(TC4DXSoCState *s, uint32_t address,
                             unsigned size)
{
    uint32_t base = address & ~0x20000000u;

    if (base < TC49_LMU_CACHED_BASE ||
        (uint64_t)base + size > TC49_LMU_CACHED_BASE +
        TC49_LMU_SIZE) {
        return NULL;
    }
    /* The SRI window is an IO region; the backing store is the RAM region. */
    return memory_region_get_ram_ptr(&s->lmu) + (base - TC49_LMU_CACHED_BASE);
}

static bool tc49_hsm_write32(TC4DXSoCState *s, uint32_t address,
                             uint32_t value)
{
    uint8_t *ptr = tc49_lmu_ptr(s, address, 4);

    if (ptr == NULL) {
        return false;
    }
    stl_le_p(ptr, value);
    return true;
}

static bool tc49_hsm_read32(TC4DXSoCState *s, uint32_t address,
                            uint32_t *value)
{
    uint8_t *ptr = tc49_lmu_ptr(s, address, 4);

    if (ptr == NULL) {
        return false;
    }
    *value = ldl_le_p(ptr);
    return true;
}

static void tc49_hsm_patch_block(TC4DXSoCState *s, uint32_t address,
                                 uint32_t value, unsigned offset)
{
    if ((address & 3) || address < 0x1000) {
        return;
    }
    tc49_hsm_write32(s, address + offset, value);
}

static void tc49_hsm_configure_ports(TC4DXSoCState *s, unsigned slot,
                                     uint32_t address)
{
    uint8_t *config = tc49_lmu_ptr(s, address, 44);
    uint32_t ports, count;

    /* VERSION invalidates the old shared configuration. SHARED supplies it. */
    s->tc49_hsm_ports[slot] = 0;
    s->tc49_hsm_port_count[slot] = 0;
    if (!config || (address & 3) || ldl_le_p(config + 4) != 2) {
        return;
    }
    ports = ldl_le_p(config + 16);
    count = ldl_le_p(config + 40);
    if ((ports & 3) || !count || count > TC49_LMU_SIZE / TC49_HSM_PORT_SIZE ||
        !tc49_lmu_ptr(s, ports, count * TC49_HSM_PORT_SIZE)) {
        return;
    }
    s->tc49_hsm_ports[slot] = ports;
    s->tc49_hsm_port_count[slot] = count;
}

static void tc49_hsm_reject_job(TC4DXSoCState *s, unsigned slot, uint32_t job)
{
    uint8_t *port;

    if (job >= s->tc49_hsm_port_count[slot]) {
        return;
    }
    port = tc49_lmu_ptr(s, s->tc49_hsm_ports[slot] +
                       job * TC49_HSM_PORT_SIZE, TC49_HSM_PORT_SIZE);
    if (!port) {
        return;
    }
    /*
     * Acknowledge receipt only after publishing an explicit failed result.
     * Leaving the job pending makes the driver spin with interrupts masked.
     * Never report cryptographic success or manufacture output/key material.
     */
    stl_le_p(port + 4, TC49_HSM_ERR_UNSUPPORTED);
    stl_le_p(port + 8, TC49_HSM_ERR_UNSUPPORTED);
    stl_le_p(port, TC49_HSM_PORT_COMPLETE);
    if (getenv("TC49_DIAG")) {
        error_report("tc49-hsm: slot%u job=%u result=0x%08x NOT_SUPPORTED",
                     slot, job, ldl_le_p(port + 4));
    }
}

static void tc49_hsm_poll(void *opaque)
{
    TC4DXSoCState *s = opaque;
    uint8_t *ram = memory_region_get_ram_ptr(&s->tc49_hsm_ram);
    uint32_t notified = 0;

    /*
     * The host writes flags, then payload, then the SRC doorbell. Polling
     * flags before that notification can acknowledge a half-written request.
     * SWC1 carries QUICK_ROUTE; SWC0 carries the other request flags.
     */
    if (s->ir.src_regs[TC49_HSM_SRC_SWC0] & R_SRC_SRR_MASK) {
        notified |= ~TC49_HT2HSMF_QUICK_ROUTE;
    }
    if (s->ir.src_regs[TC49_HSM_SRC_SWC1] & R_SRC_SRR_MASK) {
        notified |= TC49_HT2HSMF_QUICK_ROUTE;
    }

    for (unsigned slot = 0; slot < TC49_HSM_SLOTS; slot++) {
        uint8_t *host = ram + (TC49_HSM_HOST_BRIDGE - TC49_HSM_RAM_BASE) +
                        slot * TC49_HSM_HOST_SLOT_SIZE;
        uint8_t *hsm = ram + (TC49_HSM_HSM_BRIDGE - TC49_HSM_RAM_BASE) +
                       slot * TC49_HSM_HSM_SLOT_SIZE;
        uint32_t request = ldl_le_p(host + TC49_HSM_HOST_D0);
        uint32_t mirrored = ldl_le_p(hsm + TC49_HSM_HSM_D1);
        uint32_t host_ack = ldl_le_p(host + TC49_HSM_HOST_D1);
        uint32_t events = ldl_le_p(hsm + TC49_HSM_HSM_D0);
        uint32_t status = ldl_le_p(hsm + TC49_HSM_HSM_STATUS);
        uint32_t toggled = (request ^ mirrored) & notified;

        /* The bridge flags are XOR based: a request is raised and later
         * acknowledged by toggling the host bits, so the HSM side has to
         * mirror the host word exactly to keep the XOR result at zero. */
        if (toggled) {
            uint32_t data = ldl_le_p(host + TC49_HSM_HOST_REQ_DATA);

            if (toggled & (TC49_HT2HSMF_CONFIGURE | TC49_HT2HSMF_SESSION_OPEN)) {
                if (toggled & TC49_HT2HSMF_CONFIGURE) {
                    tc49_hsm_configure_ports(s, slot, data);
                    /* ecy_hsm_BridgeConfigT: errorCode = ecy_hsm_CSAI_SUCCESS.
                     * The version fields stay as the host left them. */
                    uint32_t before = 0, after = 0;

                    if (getenv("TC49_DIAG")) {
                        tc49_hsm_read32(s, data, &before);
                    }
                    tc49_hsm_patch_block(s, data, 0, 0);
                    if (getenv("TC49_DIAG")) {
                        tc49_hsm_read32(s, data, &after);
                        error_report("tc49-hsm: configure data=0x%08x "
                                     "errorCode 0x%08x -> 0x%08x",
                                     data, before, after);
                    }
                }
                if (toggled & TC49_HT2HSMF_SESSION_OPEN) {
                    /* HSM_SessionOpenT: errorCode, initialPriority, hSession. */
                    tc49_hsm_patch_block(s, data, 0, 0);
                    tc49_hsm_patch_block(s, data, 1, 8);
                }
            }
            if (toggled & (TC49_HT2HSMF_REQUEST | TC49_HT2HSMF_QUICK_ROUTE)) {
                tc49_hsm_reject_job(s, slot, data);
            }
            stl_le_p(hsm + TC49_HSM_HSM_D1, mirrored ^ toggled);
            if (getenv("TC49_DIAG") && slot == 0) {
                error_report("tc49-hsm: slot0 toggled 0x%08x request 0x%08x "
                             "data 0x%08x", toggled, request, data);
            }
        }
        if (events != host_ack) {
            stl_le_p(hsm + TC49_HSM_HSM_D0, host_ack);
        }
        if (status != TC49_HSM2HTS_READY) {
            stl_le_p(hsm + TC49_HSM_HSM_STATUS, TC49_HSM2HTS_READY);
        }
    }

    /* The HSM firmware consumes these software service requests. */
    tc4x_ir_src_clear_request(&s->ir, TC49_HSM_SRC_SWC0);
    tc4x_ir_src_clear_request(&s->ir, TC49_HSM_SRC_SWC1);

    timer_mod(s->tc49_hsm_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TC49_HSM_POLL_PERIOD_NS);
}

static void tc49_hsm_stub_enable(TC4DXSoCState *s)
{
    uint8_t *ram = memory_region_get_ram_ptr(&s->tc49_hsm_ram);

    if (s->tc49_hsm_timer) {
        return;
    }
    for (unsigned slot = 0; slot < TC49_HSM_SLOTS; slot++) {
        stl_le_p(ram + (TC49_HSM_HSM_BRIDGE - TC49_HSM_RAM_BASE) +
                 slot * TC49_HSM_HSM_SLOT_SIZE + TC49_HSM_HSM_STATUS,
                 TC49_HSM2HTS_READY);
    }
    s->tc49_hsm_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tc49_hsm_poll, s);
    timer_mod(s->tc49_hsm_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TC49_HSM_POLL_PERIOD_NS);
}

/* Optional TC49xN bring-up sampler.
 *
 * Enabled with the TC49_DIAG environment variable.  Every
 * TC49_DIAG_PERIOD_MS of guest time it emits one line with the
 * instruction pointer of each core plus the NVM/DMU/PFRWB access counters,
 * so that an offline pass over the log shows both where the guest time goes
 * and how much flash traffic the NVM stack generates.
 */
#define TC49_DIAG_PERIOD_MS 20

static void tc49_diag_tick(void *opaque)
{
    TC4DXSoCState *s = opaque;
    char pc[TC4DX_MAX_CPUS * 16 + 1];
    size_t used = 0;

    uint32_t cpus = TC4DX_SOC_GET_CLASS(s)->num_cpus;

    for (unsigned i = 0; i < TC4DX_MAX_CPUS; i++) {
        uint32_t value = i < cpus ? s->cpus[i].tricore->env.PC : 0;

        used += snprintf(pc + used, sizeof(pc) - used, " %x", value);
    }
    if (g_getenv("TC49_HSM_DUMP")) {
        static const uint32_t addresses[] = { 0xb043f498u, 0xb0525914u };

        for (unsigned n = 0; n < ARRAY_SIZE(addresses); n++) {
            uint32_t word = 0;

            error_report("tc49-hsmdump: %08x: %08x", addresses[n],
                         tc49_hsm_read32(s, addresses[n], &word) ?
                         word : 0xffffffffu);
        }
    }
    error_report("tc49-diag: pc=%s nvm_rd=%llu nvm_wr=%llu last=%x "
                 "dmu_rd=%llu dmu_wr=%llu pfrwb_rd=%llu pfrwb_wr=%llu "
                 "sparse_rd=%llu sparse_wr=%llu sparse_overflow=%llu",
                 pc + 1,
                 (unsigned long long)s->tc49_diag_nvm_reads,
                 (unsigned long long)s->tc49_diag_nvm_writes,
                 (unsigned)s->tc49_diag_nvm_last,
                 (unsigned long long)s->tc49_diag_dmu_reads,
                 (unsigned long long)s->tc49_diag_dmu_writes,
                 (unsigned long long)s->tc49_diag_pfrwb_reads,
                 (unsigned long long)s->tc49_diag_pfrwb_writes,
                 (unsigned long long)s->tc49_diag_sparse_reads,
                 (unsigned long long)s->tc49_diag_sparse_writes,
                 (unsigned long long)s->tc49_sparse_accesses_overflow);
    timer_mod(s->tc49_diag_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + TC49_DIAG_PERIOD_MS);
}

static void tc49_diag_enable(TC4DXSoCState *s)
{
    if (!g_getenv("TC49_DIAG") || s->tc49_diag_timer_armed) {
        return;
    }
    s->tc49_diag_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                      tc49_diag_tick, s);
    s->tc49_diag_timer_armed = true;
    timer_mod(s->tc49_diag_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + TC49_DIAG_PERIOD_MS);
}

/* TC49xN PFRWB (program flash read/write buffer) register files.
 *
 * The customer Mem_17_Nvm driver verifies UR_FLASHCON2 by comparing the
 * read-back value with the written value masked by the register RW bits
 * (0x00011505).  Bits such as ECCSCLR are command strobes that the hardware
 * does not store, so they must read back as zero.  All other registers keep
 * plain RAM semantics.
 */
#define TC49_PFRWB_SIZE     0x00200000
#define TC49_PFRWB_BANK     0x00008000
#define TC49_FLASHCON2_RW_MASK 0x00011505u

static uint32_t tc49_pfrwb_mask(hwaddr offset)
{
    return (offset & (TC49_PFRWB_BANK - 1)) == 0 ? TC49_FLASHCON2_RW_MASK :
                                                   UINT32_MAX;
}

static uint64_t tc49_pfrwb_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4DXSoCState *s = opaque;
    uint32_t value = 0;

    s->tc49_diag_pfrwb_reads++;
    memcpy(&value, s->tc49_pfrwb_data + offset, size);
    return value;
}

static void tc49_pfrwb_write(void *opaque, hwaddr offset, uint64_t raw,
                             unsigned size)
{
    TC4DXSoCState *s = opaque;
    hwaddr base = offset & ~3ULL;
    unsigned shift = (offset & 3) * 8;
    uint32_t value = (uint32_t)raw;
    uint32_t mask = tc49_pfrwb_mask(base);

    s->tc49_diag_pfrwb_writes++;

    if (size == 4) {
        value &= mask;
        memcpy(s->tc49_pfrwb_data + base, &value, 4);
    } else {
        uint32_t old = 0;
        uint32_t lanes = ((1U << (size * 8)) - 1) << shift;

        memcpy(&old, s->tc49_pfrwb_data + base, 4);
        old = (old & ~(lanes & mask)) | ((value << shift) & lanes & mask);
        memcpy(s->tc49_pfrwb_data + base, &old, 4);
    }
}

static const MemoryRegionOps tc49_pfrwb_ops = {
    .read = tc49_pfrwb_read,
    .write = tc49_pfrwb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void tc4dx_soc_realize_impl(DeviceState *dev_soc, Error **errp)
{
    TC4DXSoCState *s = TC4DX_SOC(dev_soc);
    TC4DXSoCClass *sc = TC4DX_SOC_GET_CLASS(s);
    DeviceState *cpu, *dev;
    SysBusDevice *busdev;
    MemoryRegion *system_memory = get_system_memory();
    MemoryRegion *dmur_storage[2] = { &s->dflash, &s->drram1 };
    int i;

    for (i = 0; i < ARRAY_SIZE(s->dmur_memdev); i++) {
        HostMemoryBackend *backend = s->dmur_memdev[i];
        MemoryRegion *mr;

        if (!backend) {
            continue;
        }
        if (!sc->tc4z) {
            error_setg(errp, "dmur%d-memdev requires a TC4Z SoC", i);
            return;
        }
        mr = host_memory_backend_get_memory(backend);
        if (!mr || memory_region_size(mr) != (i ? 128 * KiB : MiB)) {
            error_setg(errp, "dmur%d-memdev must have size %" PRIu64 " bytes", i,
                       (uint64_t)(i ? 128 * KiB : MiB));
            return;
        }
        if (!memory_region_is_ram(mr) || memory_region_is_rom(mr)) {
            error_setg(errp, "dmur%d-memdev must provide writable RAM", i);
            return;
        }
        if (host_memory_backend_is_mapped(backend)) {
            error_setg(errp, "dmur%d-memdev is already in use", i);
            return;
        }
        dmur_storage[i] = mr;
    }

    /* TC4Z DRE/CRE configuration and embedded SRAM window. */
    object_initialize_child(OBJECT(s), "dre", &s->dre, TYPE_TC4X_DRE);
    sysbus_realize(SYS_BUS_DEVICE(&s->dre), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->dre), 0, 0xF9030000);

    if (!clock_has_source(s->fosc)) {
        error_setg(errp, "osc clock must be wired up by the board code");
        return;
    }

    /* IR controller */
    dev = DEVICE(&s->ir);
    qdev_prop_set_bit(dev, "tc4x-mode", true);
    qdev_prop_set_bit(dev, "tc49-hsm-doorbells", sc->tc49);
    qdev_prop_set_uint8(dev, "num-isps", sc->tc4z ? 9 : TC4DX_MAX_CPUS);
    /* The TC49xN LETH1 DMA service requests live above 2048. */
    qdev_prop_set_uint16(dev, "num-irqs", sc->tc49 ? 4096 : 2048);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->ir), errp)) {
        return;
    }
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_mmio_map(busdev, 0, tc4dx_variant_addr(sc, 0xF4430000, 0xF0030000));
    sysbus_mmio_map(busdev, 1, tc4dx_variant_addr(sc, 0xF4432000, 0xF0032000));

    /* Clock controller */
    dev = DEVICE(&s->clock);
    qdev_prop_set_bit(dev, "tc4z-mode", sc->tc4z);
    qdev_connect_clock_in(dev, "fosc", s->fosc);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->clock), errp)) {
        return;
    }
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_mmio_map(busdev, 0, 0xF0064000);

    for (i = 0; i < TC4DX_MAX_CPUS; i++) {
        memory_region_add_subregion(system_memory, 0, &s->cpus[i].container);
        cpu = DEVICE(&s->cpus[i]);
        qdev_prop_set_string(cpu, "cpu-type", TRICORE_CPU_TYPE_NAME("tc4x"));
        qdev_prop_set_uint8(cpu, "cpu-id", i);
        qdev_prop_set_bit(cpu, "start-powered-off", i != 0);
        if (sc->tc4z) {
            static const uint32_t flash_offsets[] = { 0, 4, 8, 10, 14, 18 };
            static const uint32_t flash_sizes[] = { 4, 4, 2, 4, 4, 2 };

            qdev_prop_set_bit(cpu, "native-dlmu", true);
            qdev_prop_set_bit(cpu, "native-dspr", true);
            qdev_prop_set_bit(cpu, "native-pspr-alias", true);
            qdev_prop_set_uint32(cpu, "pflash-offset", flash_offsets[i] * MiB);
            qdev_prop_set_uint32(cpu, "pflash-size", flash_sizes[i] * MiB);
            /* Board boot entry after Boot Firmware; no Boot ROM is shipped. */
            qdev_prop_set_uint32(cpu, "reset-vector", 0xA0010000);
        }
        object_property_set_link(OBJECT(cpu), "ir", OBJECT(&s->ir), &error_abort);
        qdev_connect_clock_in(cpu, "fstm", s->clock.fstm);
        qdev_connect_clock_in(cpu, "fcpu", s->clock.fsri);
        object_property_set_link(OBJECT(cpu), "memory", OBJECT(system_memory),
                                 &error_abort);
        object_property_set_link(OBJECT(cpu), "ir", OBJECT(&s->ir),
                                 &error_abort);
        if (!sysbus_realize(SYS_BUS_DEVICE(cpu), errp)) {
            return;
        }
        qdev_connect_gpio_out_named(
            DEVICE(&s->ir), "isp", i,
            qdev_get_gpio_in_named(cpu, "tricore.irq", 0));
        /* Virtualization is disabled: STM VM1 uses SR2 and SR3. */
        for (unsigned n = 0; n < 2; n++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(cpu), n,
                qdev_get_gpio_in_named(DEVICE(&s->ir), "irq",
                                       8 + 0x10 * i + 2 + n));
        }
    }

    if (sc->tc4z) {
        object_initialize_child(OBJECT(s), "scu-trap", &s->scu_trap,
                                TYPE_TC4X_SCU_TRAP);
        dev = DEVICE(&s->scu_trap);
        if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF00240E8);
        for (i = 0; i < TC4DX_MAX_CPUS; i++) {
            qdev_connect_gpio_out_named(dev, "nmi", i,
                qdev_get_gpio_in_named(DEVICE(&s->cpus[i]), "tricore.nmi", 0));
        }
        object_initialize_child(OBJECT(s), "wtu", &s->wtu, TYPE_TC4X_WTU);
        dev = DEVICE(&s->wtu);
        qdev_prop_set_bit(dev, "boot-firmware", s->watchdog_boot_firmware);
        qdev_connect_clock_in(dev, "fspb", s->clock.fspb);
        if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF0000000);
        object_initialize_child(OBJECT(s), "smu", &s->smu, TYPE_TC4X_SMU);
        dev = DEVICE(&s->smu);
        /* Backup oscillator is independent of the selectable system clock. */
        clock_set_hz(s->smu.fback, 100000000);
        qdev_connect_clock_in(dev, "fspb", s->clock.fspb);
        if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF0029000);
        for (i = 0; i < TC4DX_MAX_CPUS; i++) {
            TriCoreCPU *core = s->cpus[i].tricore;

            /* TC4Z CPU0..5 access protection: ALMSF0..5 bit 1. */
            qdev_connect_gpio_out_named(DEVICE(core), "apu-alarm", 0,
                qdev_get_gpio_in_named(dev, "sf-pulse", 32 * i + 1));
            core->register_apu_opaque = s;
            core->register_apu_violation = tc4dx_cpu_register_violation;
        }
        for (i = 0; i < 4; i++) {
            qdev_connect_gpio_out_named(dev, "nmi", i,
                qdev_get_gpio_in_named(DEVICE(&s->scu_trap), "trap", 4 + i));
            qdev_connect_gpio_out_named(dev, "run", i,
                qdev_get_gpio_in_named(DEVICE(&s->wtu), "smu-run", i));
        }
        for (i = 0; i < 6; i++) {
            qdev_connect_gpio_out_named(dev, "irq", i,
                qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 1200 + i));
            qdev_connect_gpio_out_named(DEVICE(&s->wtu), "alarm", i,
                qdev_get_gpio_in_named(dev, "sf", 256 + i));
        }
        for (i = 1; i < TC4DX_MAX_CPUS; i++) {
            qdev_connect_gpio_out_named(dev, "cpu-reset", i - 1,
                qdev_get_gpio_in_named(DEVICE(&s->cpus[i]), "kernel-reset", 0));
        }
        qdev_connect_gpio_out_named(DEVICE(&s->wtu), "alarm", 7,
            qdev_get_gpio_in_named(dev, "sf", 262));
        qdev_connect_gpio_out_named(DEVICE(&s->wtu), "alarm", 8,
            qdev_get_gpio_in_named(dev, "sf", 263));
        object_initialize_child(OBJECT(s), "smm", &s->smm, TYPE_TC4X_SMM);
        qdev_connect_gpio_out_named(DEVICE(&s->smm), "peripheral-init-done", 0,
            qdev_get_gpio_in_named(DEVICE(s), "peripheral-init-done", 0));
        object_property_set_link(OBJECT(&s->smm), "smu", OBJECT(&s->smu),
                                 &error_abort);
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->smm), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->smm), 0, 0xF0060000);
        for (i = 0; i < TC4DX_MAX_CPUS; i++) {
            qdev_connect_gpio_out_named(DEVICE(&s->cpus[i].stm), "reset", 0,
                qdev_get_gpio_in_named(DEVICE(&s->smm), "stm-reset", i));
            qdev_connect_gpio_out_named(DEVICE(&s->smm), "stm-enable", i,
                qdev_get_gpio_in_named(DEVICE(&s->cpus[i].stm),
                                       "reset-enable", 0));
            qdev_connect_gpio_out_named(DEVICE(&s->smm), "prot-init", i,
                qdev_get_gpio_in_named(DEVICE(&s->cpus[i]), "prot-init", 0));
        }
        for (i = 0; i < 4; i++) {
            qdev_connect_gpio_out_named(DEVICE(&s->smu), "reset", i,
                qdev_get_gpio_in_named(DEVICE(&s->smm), "smu-reset", i));
            qdev_connect_gpio_out_named(DEVICE(&s->smm), "reset-group", i,
                qdev_get_gpio_in_named(DEVICE(s), "reset-group", i));
        }
        qdev_connect_gpio_out_named(DEVICE(&s->smm), "warm-reset", 0,
            qdev_get_gpio_in_named(DEVICE(&s->smu), "warm-reset", 0));
        qdev_connect_gpio_out_named(DEVICE(&s->smm), "application-reset", 0,
            qdev_get_gpio_in_named(DEVICE(s), "application-reset", 0));
        qdev_connect_gpio_out_named(DEVICE(&s->smm), "debug-retention", 0,
            qdev_get_gpio_in_named(DEVICE(s), "dma-debug", 0));
        qdev_connect_gpio_out_named(DEVICE(&s->smm), "ocds-enable-out", 0,
            qdev_get_gpio_in_named(DEVICE(s), "dma-debug", 1));
        qdev_connect_gpio_out_named(DEVICE(&s->smm), "permanent-reset", 0,
            qdev_get_gpio_in_named(DEVICE(s), "permanent-reset", 0));
        for (i = 0; i < 2; i++) {
            g_autofree char *name = g_strdup_printf("dma%u", i);
            unsigned channels = i ? 64 : 128;
            unsigned ch_src = i ? 608 : 460;
            unsigned err_src = i ? 588 : 440;
            object_initialize_child(OBJECT(s), name, &s->native_dma[i],
                                    TYPE_TC4X_DMA);
            dev = DEVICE(&s->native_dma[i]);
            qdev_prop_set_uint16(dev, "channels", channels);
            qdev_prop_set_uint8(dev, "tos", 7 + i);
            qdev_prop_set_uint8(dev, "tag-base", i ? 32 : 16);
            object_property_set_link(OBJECT(dev), "ir", OBJECT(&s->ir),
                                     &error_abort);
            qdev_connect_clock_in(dev, "fclock", s->clock.fsri);
            qdev_connect_clock_in(dev, "fstm", s->clock.fstm);
            if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
                return;
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0,
                            tc4dx_variant_addr(sc, 0xF4410000, 0xF0010000) +
                            i * 0x4000);
            /* TC4Z: DMA0/1 lockstep mismatch -> ALMSF13[11]/[15]. */
            qdev_connect_gpio_out_named(dev, "alarm", 0,
                qdev_get_gpio_in_named(DEVICE(&s->smu), "sf-pulse", 427 + i * 4));
            qdev_connect_gpio_out_named(DEVICE(&s->ir), "isp", 7 + i,
                                       qdev_get_gpio_in_named(dev, "icu", 0));
            for (unsigned c = 0; c < channels; c++) {
                sysbus_connect_irq(SYS_BUS_DEVICE(dev), c,
                    qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", ch_src + c));
            }
            for (unsigned p = 0; p < channels / 8; p++) {
                sysbus_connect_irq(SYS_BUS_DEVICE(dev), 128 + p,
                    qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", err_src + p));
            }
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), 144,
                qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", err_src + 16));
        }
        for (i = 0; i < 8; i++) {
            g_autofree char *name = g_strdup_printf("qspi%u", i);
            object_initialize_child(OBJECT(s), name, &s->qspi[i],
                                    TYPE_TC4X_QSPI);
            dev = DEVICE(&s->qspi[i]);
            qdev_prop_set_string(dev, "bus-name", name);
            qdev_connect_clock_in(dev, "fspb", s->clock.fspb);
            qdev_connect_clock_in(dev, "fqspi", s->clock.fqspi);
            if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
                return;
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0,
                            tc4dx_variant_addr(sc, 0xF4401000, 0xF0001000) +
                            i * 0x200);
            for (unsigned n = 0; n < 5; n++) {
                sysbus_connect_irq(SYS_BUS_DEVICE(dev), n,
                    qdev_get_gpio_in_named(DEVICE(&s->ir), "irq",
                                           280 + i * 5 + n));
            }
        }
        if (!sc->tc49 && s->e52141) {
            Error *local_err = NULL;
            DeviceState *e52141 = qdev_new(TYPE_TC4X_E52141);

            object_property_add_child(OBJECT(s), "e52141-spi",
                                      OBJECT(e52141));
            if (!ssi_realize_and_unref(e52141, s->qspi[7].bus,
                                       &local_err)) {
                error_propagate(errp, local_err);
                return;
            }
            qdev_connect_gpio_out_named(DEVICE(&s->qspi[7]), "cs", 0,
                qdev_get_gpio_in_named(e52141, SSI_GPIO_CS, 0));
        }
        for (i = 0; i < 2; i++) {
            g_autofree char *name = g_strdup_printf("sent%u", i);
            object_initialize_child(OBJECT(s), name, &s->sent[i], TYPE_TC4X_SENT);
            dev = DEVICE(&s->sent[i]);
            qdev_connect_clock_in(dev, "fclock", s->clock.fspb);
            if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
                return;
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0,
                            tc4dx_variant_addr(sc, 0xF4403000, 0xF0003000) +
                            i * 0x1000);
            for (unsigned n = 0; n < 10; n++) {
                sysbus_connect_irq(SYS_BUS_DEVICE(dev), n,
                    qdev_get_gpio_in_named(DEVICE(&s->ir), "irq",
                                           388 + i * 10 + n));
            }
        }
        for (i = 0; i < 7; i++) {
            g_autofree char *name = g_strdup_printf("vmt%d", i);
            object_initialize_child(OBJECT(s), name, &s->vmt[i], TYPE_TC4X_VMT);
            dev = DEVICE(&s->vmt[i]);
            qdev_prop_set_uint8(dev, "instance", i);
            qdev_prop_set_bit(dev, "tc49-shells", sc->tc49);
            qdev_connect_clock_in(dev, "fclock", s->clock.fsri);
            if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
                return;
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF0400000 + i * 0x20000);
        }
        object_initialize_child(OBJECT(s), "hsphy", &s->hsphy,
                                TYPE_TC4X_HSPHY);
        qdev_connect_clock_in(DEVICE(&s->hsphy), "fref", s->fosc);
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->hsphy), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->hsphy), 0, 0xF2000000);
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->hsphy), 1, 0xF2800000);
        object_initialize_child(OBJECT(s), "adc", &s->adc, TYPE_TC4X_ADC);
        qdev_connect_clock_in(DEVICE(&s->adc), "fclock", s->clock.fspb);
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->adc), errp)) {
            return;
        }
        /* Both variants are driven through the 0xF5 window; TC49xN adds an
         * 0xE5 AXI alias that stays with the unimplemented stub for now. */
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->adc), 0, 0xF5000000);
        /* TC49's extra TMADC storage must not enlarge the TC4Z aperture. */
        memory_region_set_size(&s->adc.tmadc_mmio,
                               (sc->tc49 ? 7 : 5) * 0x800);
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->adc), 1, 0xF5020000);
        object_initialize_child(OBJECT(s), "egtm", &s->egtm, TYPE_TC4X_EGTM);
        /* The TC4Z eGTM has TBU0..2; the TC49 GTM adds dependent TBU3. */
        s->egtm.has_tbu_ch3 = sc->tc49;
        qdev_connect_clock_in(DEVICE(&s->egtm), "fegtm", s->clock.fegtm);
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->egtm), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->egtm), 0,
                        tc4dx_variant_addr(sc, 0xF90E0000, 0xE90E0000));
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->egtm), 1,
                        tc4dx_variant_addr(sc, 0xF9080000, 0xE9080000));
        for (i = 0; i < ARRAY_SIZE(s->qspi); i++) {
            qdev_connect_gpio_out_named(DEVICE(&s->egtm), "qspi-trigger", i,
                qdev_get_gpio_in_named(DEVICE(&s->qspi[i]), "trigger", 1));
        }
        for (i = 0; i < 24; i++) {
            /* TOM0..2: eight service requests per sixteen channels. */
            sysbus_connect_irq(SYS_BUS_DEVICE(&s->egtm), i,
                qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 1992 + i));
        }
        for (i = 0; i < ARRAY_SIZE(s->i2c); i++) {
            g_autofree char *name = g_strdup_printf("i2c%u", i);
            TC4xI2cState *i2c = &s->i2c[i];
            object_initialize_child(OBJECT(s), name, i2c, TYPE_TC4X_I2C);
            qdev_prop_set_string(DEVICE(i2c), "bus-name", name);
            qdev_connect_clock_in(DEVICE(i2c), "fi2c", s->clock.fi2c);
            if (!sysbus_realize(SYS_BUS_DEVICE(i2c), errp)) {
                return;
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(i2c), 0,
                            tc4dx_variant_addr(sc, 0xF44C0000, 0xF00C0000) +
                            i * 0x20000);
            for (unsigned n = 0; n < 3; n++) {
                sysbus_connect_irq(SYS_BUS_DEVICE(i2c), n,
                    qdev_get_gpio_in_named(DEVICE(&s->ir), "irq",
                                           376 + i * 4 + n));
            }
        }
        /* EEPROM extents confirmed by the TC4Z MCAL Mem_17_Nvm_Cfg.c. */
        for (i = 0; i < ARRAY_SIZE(s->dmur_memdev); i++) {
            MemoryRegion *window = i ? &s->drram1 : &s->dflash;
            const char *name = i ? "tc4z-drram1" : "tc4z-dflash";
            uint64_t size = i ? 128 * KiB : MiB;

            if (s->dmur_memdev[i]) {
                /* Preserve supplied contents, including on the first boot. */
                vmstate_register_ram(dmur_storage[i], dev_soc);
                memory_region_init_alias(window, OBJECT(s), name,
                                         dmur_storage[i], 0, size);
                host_memory_backend_set_mapped(s->dmur_memdev[i], true);
            } else if (sc->tc49 && !i) {
                /* Tracing window for the Fee/Fls RRAM data area. */
                s->tc49_nvm_data = g_malloc0(size);
                memory_region_init_io(&s->tc49_nvm_log, OBJECT(s), &tc49_nvm_ops,
                                      s, name, size);
                window = &s->tc49_nvm_log;
            } else {
                memory_region_init_ram(window, OBJECT(s), name, size,
                                       &error_fatal);
                /* TC49xN stores NVM data in RRAM whose erased pattern is 0x00
                 * (RBA_FEEFS2_PRV_CFG_ERASE_PATTERN_8BIT); the TC4Zx DFLASH
                 * window keeps the classic 0xff erased state. */
                memset(memory_region_get_ram_ptr(window), sc->tc49 ? 0x00 : 0xff,
                       size);
            }
            memory_region_add_subregion(system_memory,
                                        i ? 0xae800000 : 0xae000000, window);
        }
        for (i = 0; i < ARRAY_SIZE(s->nvmr); i++) {
            static const hwaddr base[] = {
                0xF8080000, 0xF80C0000,
                0xF8410000, 0xF8420000, 0xF8450000, 0xF8460000,
                0xF8490000, 0xF84A0000, 0xF84D0000, 0xF84E0000,
                0xF8510000, 0xF8520000, 0xF8550000, 0xF8560000,
                0xF8590000,
            };
            g_autofree char *name = g_strdup_printf("nvmr%d", i);
            object_initialize_child(OBJECT(s), name, &s->nvmr[i], TYPE_TC4X_NVMR);
            qdev_prop_set_bit(DEVICE(&s->nvmr[i]), "data-memory", i < 2);
            if (i < 2) {
                object_property_set_link(OBJECT(&s->nvmr[i]), "storage",
                    OBJECT(dmur_storage[i]), &error_abort);
                qdev_prop_set_uint32(DEVICE(&s->nvmr[i]), "storage-base",
                                    i ? 0xAE800000 : 0xAE000000);
            }
            if (!sysbus_realize(SYS_BUS_DEVICE(&s->nvmr[i]), errp)) {
                return;
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(&s->nvmr[i]), 0, base[i]);
        }
        for (i = 0; i < 6; i++) {
            g_autofree char *name = g_strdup_printf("lmu-config%d", i);
            object_initialize_child(OBJECT(s), name, &s->lmu_cfg[i],
                                    TYPE_TC4X_LMU_CFG);
            if (!sysbus_realize(SYS_BUS_DEVICE(&s->lmu_cfg[i]), errp)) {
                return;
            }
            /* TC4Z LMU4/5 share LMU0/1 APU alarm bits. */
            qdev_connect_gpio_out_named(DEVICE(&s->lmu_cfg[i]),
                "apu-alarm", 0, qdev_get_gpio_in_named(DEVICE(&s->smu),
                    "sf-pulse", 225 + (i % 4) * 7));
            sysbus_mmio_map(SYS_BUS_DEVICE(&s->lmu_cfg[i]), 0,
                           0xFB000000 + i * 0x10000);
        }
        if (!tc4x_lmu_memory_init(&s->lmu_memory, OBJECT(s), &s->lmu,
                                  s->lmu_cfg, errp)) {
            return;
        }
        memory_region_add_subregion(system_memory, 0x90400000,
                                    &s->lmu_memory.window);
        memory_region_init_alias(&s->lmu_uncached, OBJECT(s), "tc4z-lmu-nc",
                                 &s->lmu_memory.window, 0, 5 * MiB);
        memory_region_add_subregion(system_memory, 0xB0400000,
                                    &s->lmu_uncached);
        for (i = 0; i < TC4DX_MAX_CPUS; i++) {
            TC4xCPUState *c = &s->cpus[i];

            c->tricore->sri_opaque = s;
            c->tricore->sri_access = tc4dx_sri_access;
            /* Includes the unmapped gap; failed translations remain faults. */
            c->tricore->sri_memory_base = 0x90000000;
            c->tricore->sri_memory_size = 7 * MiB;
            c->tricore->sri_alias_mask = 0x20000000;
            for (unsigned bank = 0; bank < TC4DX_MAX_CPUS; bank++) {
                TC4xCPUState *target = &s->cpus[bank];

                for (unsigned alias = 0; alias < 2; alias++) {
                    TC4xCpuRamWindow *window = &target->dlmu_window[alias];
                    MemoryRegion *normal = &s->cpu_dlmu_alias[i][bank][alias];
                    MemoryRegion *debug = &s->cpu_debug_dlmu_alias[i][bank][alias];

                    memory_region_init_alias(normal, OBJECT(s), "cpu-dlmu",
                                             &target->dlmu, 0, target->dlmu_size);
                    memory_region_add_subregion(&c->local_container,
                                                window->base, normal);
                    memory_region_init_alias(debug, OBJECT(s), "cpu-debug-dlmu",
                                             &window->mmio, 0, target->dlmu_size);
                    memory_region_add_subregion(&c->debug_container,
                                                window->base, debug);
                }
            }
            for (unsigned bank = 0; bank < TC4DX_MAX_CPUS; bank++) {
                TC4xCPUState *target = &s->cpus[bank];
                hwaddr base = target->dspr_window.base;

                c->tricore->sri_dspr_size[bank] = target->dpsr_size;
                memory_region_init_alias(&s->cpu_dspr_alias[i][bank], OBJECT(s),
                    "cpu-dspr", &target->dspr, 0, target->dpsr_size);
                memory_region_add_subregion(&c->local_container, base,
                                             &s->cpu_dspr_alias[i][bank]);
                memory_region_init_alias(&s->cpu_debug_dspr_alias[i][bank],
                    OBJECT(s), "cpu-debug-dspr", &target->dspr_window.mmio,
                    0, target->dpsr_size);
                memory_region_add_subregion(&c->debug_container, base,
                                             &s->cpu_debug_dspr_alias[i][bank]);
            }
            memory_region_init_alias(&s->cpu_debug_dspr_local[i], OBJECT(s),
                "cpu-debug-dspr-local", &c->dspr_window.mmio, 0, c->dpsr_size);
            memory_region_add_subregion(&c->debug_container, 0xd0000000,
                                         &s->cpu_debug_dspr_local[i]);
            for (unsigned alias = 0; alias < 2; alias++) {
                hwaddr base = 0x90400000ULL + alias * 0x20000000ULL;

                memory_region_init_alias(&s->cpu_lmu_alias[i][alias], OBJECT(s),
                                         "cpu-lmu", &s->lmu, 0, 5 * MiB);
                memory_region_add_subregion(&c->local_container, base,
                                            &s->cpu_lmu_alias[i][alias]);
                memory_region_init_alias(&s->cpu_debug_lmu_alias[i][alias],
                                         OBJECT(s), "cpu-debug-lmu",
                                         &s->lmu_memory.window, 0, 5 * MiB);
                memory_region_add_subregion(&c->debug_container, base,
                                            &s->cpu_debug_lmu_alias[i][alias]);
            }
        }
        if (getenv("TC4X_STACKWATCH")) {
            memory_region_init_io(&s->diagnostic_stack_watch, OBJECT(s),
                                 &diagnostic_stack_ops, s, "diagnostic-stack", 4);
            memory_region_add_subregion_overlap(&s->cpus[0].dspr, 0x1a9e8,
                                                &s->diagnostic_stack_watch, 10);
        }
        /* VMT operations use the memory's internal test port, not SRI. */
        for (i = 0; i < 7; i++) {
            s->vmt[i].lmu_ram = &s->lmu;
            s->vmt[i].lmu_as = &s->lmu_memory.internal_as;
        }

        /* Separate A/B image storage; swap/control semantics are not implied. */
        memory_region_init_ram(&s->pflash_b, OBJECT(s), "tc4z-pflash-b",
                               20 * MiB, &error_fatal);
        memset(memory_region_get_ram_ptr(&s->pflash_b), 0xff, 20 * MiB);
        memory_region_add_subregion(system_memory, 0x82000000, &s->pflash_b);
        memory_region_init_alias(&s->pflash_b_uncached, OBJECT(s),
                                 "tc4z-pflash-b-nc", &s->pflash_b, 0, 20 * MiB);
        memory_region_add_subregion(system_memory, 0xA2000000,
                                    &s->pflash_b_uncached);
        memory_region_init_ram(&s->ucb, OBJECT(s), "tc4z-ucb", 80 * KiB,
                               &error_fatal);
        memset(memory_region_get_ram_ptr(&s->ucb), 0xff, 80 * KiB);
        /* UCB0 word 2 holds the product chip ID: bits 29..26 = PROD.
         * The TC49xN HSM host driver derives its register tables from this
         * field (0x9 = TC49x); the TC4Zx default keeps 0xff (erased). */
        if (sc->tc49) {
            stl_le_p(memory_region_get_ram_ptr(&s->ucb) + 8, 0x24000000u);
        }
        memory_region_add_subregion(system_memory, 0xAE400000, &s->ucb);
    }

    create_unimplemented_device("tc4x-sfr", 0xF0000000, 0x400000);

    if (sc->tc4z && !sc->tc49) {
        memory_region_init_io(&s->cbs_iosr, OBJECT(s), &tc4z_cbs_iosr_ops, s,
                              "tc4z-cbs-iosr", 4);
        memory_region_add_subregion(system_memory, 0xFA180088, &s->cbs_iosr);
    }

    if (sc->tc49) {
        /* TC49xN relocates several module blocks outside the TC4Zx SFR
         * window: EGTM at 0xE9080000, ADC at 0xE5000000, CAN at 0xF0300000,
         * QSPI/INT/SRC plus the 0xF44x blocks at 0xF00x0000. Keep the rest of
         * the peripheral space non-faulting until native models cover it;
         * these stubs have a lower priority than every real device. */
        /* Flash/NVM support: RAM backed PFRWB banks plus the DMU command
         * interface.  Both stay below the priority of real devices. */
        s->tc49_pfrwb_data = g_malloc0(TC49_PFRWB_SIZE);
        memory_region_init_io(&s->tc49_nvm_ram, OBJECT(s), &tc49_pfrwb_ops, s,
                              "tc49-pfrwb", TC49_PFRWB_SIZE);
        memory_region_add_subregion_overlap(system_memory, 0xF8400000,
                                            &s->tc49_nvm_ram, -999);
        memory_region_init_io(&s->tc49_dmu, OBJECT(s), &tc49_dmu_ops, s,
                              "tc49-dmu", 0x1000);

        /* CPUCS access-enable window (0xF898E000): the TC49xN HSM host driver
         * checks ACCENSPR0/1 to decide whether the HSM bridge regions are
         * reachable.  RAM backed with all master enables set. */
        memory_region_init_ram(&s->tc49_cpucs, OBJECT(s), "tc49-cpucs",
                               0x1000, &error_fatal);
        {
            uint8_t *cs = memory_region_get_ram_ptr(&s->tc49_cpucs);

            memset(cs, 0, 0x1000);
            stl_le_p(cs + 0x200, 0xffffffffu); /* ACCENSPR0_WRA */
            stl_le_p(cs + 0x208, 0xffffffffu); /* ACCENSPR0_RDA */
            stl_le_p(cs + 0x220, 0xffffffffu); /* ACCENSPR1_WRA */
            stl_le_p(cs + 0x228, 0xffffffffu); /* ACCENSPR1_RDA */
        }
        memory_region_add_subregion_overlap(system_memory, 0xF898E000,
                                            &s->tc49_cpucs, -999);

        /* HSM internal RAM seen through the host bridge (0x10000000).  The
         * CP's HSM host driver reads the IPC descriptors the HSM firmware
         * would publish; without an HSM model the window stays zero filled
         * so the reads no longer raise bus errors. */
        memory_region_init_ram(&s->tc49_hsm_ram, OBJECT(s), "tc49-hsm-ram",
                               4 * MiB, &error_fatal);
        memset(memory_region_get_ram_ptr(&s->tc49_hsm_ram), 0, 4 * MiB);
        memory_region_add_subregion_overlap(system_memory, 0x10000000,
                                            &s->tc49_hsm_ram, -999);
        memory_region_add_subregion_overlap(system_memory, 0xF8040000,
                                            &s->tc49_dmu, -999);

        create_unimplemented_device("tc49-periph-e", 0xE4000000, 0x06000000);
        memory_region_init_io(&s->tc49_sparse, OBJECT(s), &tc49_sparse_ops, s,
                              "tc49-periph", TC49_SPARSE_SIZE);
        memory_region_add_subregion_overlap(system_memory, TC49_SPARSE_BASE,
                                            &s->tc49_sparse, -1000);
        tc49_diag_enable(s);
        tc49_hsm_stub_enable(s);
    }

    /* TC49xN only integrates ASCLIN0..7; higher instances stay unmapped so
     * that they cannot shadow other blocks in the 0xF02C1xxx.. window.
     * Every child device must still be realized. */
    unsigned num_asclin = sc->tc49 ? 8 : TC4DX_MAX_ASCLIN;
    for (i = 0; i < TC4DX_MAX_ASCLIN; i++) {
        dev = DEVICE(&s->asclin[i]);
        qdev_prop_set_chr(DEVICE(&s->asclin[i]), "chardev", serial_hd(i));
        qdev_prop_set_bit(DEVICE(&s->asclin[i]), "tc4x-regs", sc->tc4z);
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->asclin[i]), errp)) {
            return;
        }
        if (i >= (int)num_asclin) {
            continue;
        }
        busdev = SYS_BUS_DEVICE(dev);
        sysbus_mmio_map(busdev, 0,
                        tc4dx_variant_addr(sc, 0xF46C0000, 0xF02C0000) +
                        0x200 * i);
        sysbus_connect_irq(
            busdev, 0,
            qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 173 + i * 3));
        sysbus_connect_irq(
            busdev, 1,
            qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 172 + i * 3));
        sysbus_connect_irq(
            busdev, 2,
            qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 174 + i * 3));
    }

    /* TC4Dx MCMCAN control windows; each channel has private message state. */
    static const hwaddr mcan_base_tc4z[TC4DX_MAX_MCAN] = {
        0xF4710000, 0xF4730000, 0xF4750000, 0xF4770000, 0xF4790000,
    };
    static const hwaddr mcan_base_tc49[TC4DX_MAX_MCAN] = {
        0xF0310000, 0xF0330000, 0xF0350000, 0xF0370000, 0xF0390000,
    };
    const hwaddr *mcan_base = sc->tc49 ? mcan_base_tc49 : mcan_base_tc4z;
    for (i = 0; i < TC4DX_MAX_MCAN; i++) {
        if (sc->tc4z) {
            g_autofree char *name = g_strdup_printf("can%u", i);
            object_initialize_child(OBJECT(s), name, &s->native_can[i],
                                    TYPE_TC4X_CAN);
            dev = DEVICE(&s->native_can[i]);
            qdev_prop_set_uint32(dev, "ram-size", i ? 0x5000 : 0x9000);
            qdev_prop_set_uint32(dev, "diag-id", i);
            qdev_connect_clock_in(dev, "fmcan", s->clock.fmcan);
            qdev_connect_clock_in(dev, "fmcanh", s->clock.fmcanh);
            for (unsigned node = 0; node < 4; node++) {
                if (s->node_canbus[i * 4 + node]) {
                    g_autofree char *link = g_strdup_printf("canbus%u", node);
                    object_property_set_link(OBJECT(dev), link,
                        OBJECT(s->node_canbus[i * 4 + node]), &error_abort);
                }
                qdev_connect_gpio_out_named(DEVICE(&s->egtm), "can-trigger",
                    i * 4 + node, qdev_get_gpio_in_named(dev, "timer-trigger",
                                                        node * 3 + 2));
            }
        } else {
            dev = DEVICE(&s->mcan[i]);
            object_property_set_link(OBJECT(dev), "dma", OBJECT(&s->dma),
                                     &error_abort);
        }
        if (s->canbus) {
            object_property_set_link(OBJECT(dev), "canbus",
                                     OBJECT(s->canbus), &error_abort);
        }
        if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, mcan_base[i]);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1,
                        sc->tc4z ? mcan_base[i] - 0x10000 :
                                   mcan_base[i] + 0x3000);
        /* Keep all documented service-request outputs visible at the TC4x
         * interrupt router; the controller core assigns event meaning. */
        for (unsigned irq = 0; irq < 16; irq++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), irq,
                qdev_get_gpio_in_named(DEVICE(&s->ir), "irq",
                                       (sc->tc4z ? 772 : 700) + i * 16 + irq));
        }
    }

    if (sc->tc4z) {
        object_initialize_child(OBJECT(s), "geth", &s->geth, TYPE_TC4X_GETH);
        dev = DEVICE(&s->geth);
        qemu_configure_nic_device(dev, true, NULL);
        qdev_connect_clock_in(dev, "fgeth", s->clock.fgeth);
        if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF9000000);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, 0xF9020000);
        for (unsigned n = 0; n < 21; n++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), n,
                qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 690 + n));
        }
    } else {
        dev = DEVICE(&s->eth);
        object_property_set_link(OBJECT(dev), "dma", OBJECT(&s->dma),
                                 &error_abort);
        if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF9000000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 700));
    }

    /* TC49xN: the customer Ethernet stack drives LETH1 (0xF9440000) through
     * the DWC XGMAC register map; the model attaches the host backend and
     * raises the DMA service requests the MCAL driver enables. */
    if (sc->tc49) {
        dev = DEVICE(&s->leth1);
        qemu_configure_nic_device(dev, true, NULL);
        if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF9440000);
        /* TC49xN puts the SRC window at 0xF0032000, so the LETH1 DMA
         * requests are SRC_LETH1_DMATX0..3 = 0xF0032B98..0xA4 (742..745)
         * and SRC_LETH1_DMARX0..3 = 0xF0032BB8..0xC4 (750..753).  Using the
         * absolute low-16-bit offsets instead would raise SRC #2786/#2798,
         * which the customer stack never enables and so never services.
         */
        for (unsigned n = 0; n < 4; n++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), n,
                qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 742 + n));
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), 8 + n,
                qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 750 + n));
        }
        tc4x_leth_set_address_space(&s->leth1,
                                    CPU(s->cpus[0].tricore)->as, &s->lmu,
                                    &s->lmu_memory.internal_as);
    }

    /* TC4Dx LETH0 has a separate register window and service request group.
     * The TC49xN Ethernet stack uses LETH1 above, so the legacy model stays
     * without a host backend. */
    dev = DEVICE(&s->leth);
    object_property_set_link(OBJECT(dev), "dma", OBJECT(&s->dma),
                             &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF9400000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 710));

    /* TC4Dx provides two ERAY instances at the public IfxEray base addresses. */
    static const hwaddr eray_base_tc4z[2] = { 0xF441C000, 0xF441D000 };
    static const hwaddr eray_base_tc49[2] = { 0xF001C000, 0xF001D000 };
    const hwaddr *eray_base = sc->tc49 ? eray_base_tc49 : eray_base_tc4z;
    for (i = 0; i < 2; i++) {
        dev = DEVICE(&s->eray[i]);
        /* TC4x public profile uses a 16 KiB message window and the portable
         * 64-byte payload fixture. */
        qdev_prop_set_uint32(dev, "message-ram-size", 0x4000);
        qdev_prop_set_uint32(dev, "payload-max", 64);
        if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, eray_base[i]);
        /* Keep each message RAM outside the adjacent ERAY register window. */
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, eray_base[i] + 0x2000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in_named(DEVICE(&s->ir), "irq",
                                                  tc4dx_eray_src[i][0]));
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                           qdev_get_gpio_in_named(DEVICE(&s->ir), "irq",
                                                  tc4dx_eray_src[i][1]));
    }
    dev = DEVICE(&s->dma);
    if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
        return;
    }
    if (!sc->tc4z) {
        /* TC4Z's F0000000 is WTU, not the legacy DMA prototype. */
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF0000000);
    }
    dev = DEVICE(&s->port);
    if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF000A000);
    if (sc->tc4z) {
        /* PADCFG SFR extents, not a physical package/bondout table.
         * ACCEN.GRP and the typed Ifx_P expose eight groups. The generated
         * flat header also contains contradictory ACCGRP8..15 aliases;
         * those must not overlap the LDO/trim registers in this model.
         * TC49xN exposes a different port set and pad counts than TC4Zx. */
        static const TC4DXPortDesc ports_tc4z[] = {
            { 0, 16 }, { 1, 16 }, { 2, 16 }, { 3, 16 }, { 4, 10 },
            { 10, 16 }, { 13, 16 }, { 14, 16 }, { 15, 16 }, { 16, 15 },
            { 20, 15 }, { 21, 8 }, { 22, 12 }, { 23, 8 }, { 25, 2 },
            { 30, 16 }, { 31, 8 }, { 32, 8 }, { 33, 16 }, { 34, 6 },
            { 35, 6 }, { 40, 15 },
        };
        static const TC4DXPortDesc ports_tc49[] = {
            { 0, 16 }, { 1, 16 }, { 2, 16 }, { 10, 16 }, { 11, 16 },
            { 12, 2 }, { 13, 16 }, { 14, 16 }, { 15, 16 }, { 20, 15 },
            { 21, 8 }, { 22, 12 }, { 23, 8 }, { 24, 15 }, { 25, 16 },
            { 26, 2 }, { 30, 16 }, { 31, 8 }, { 32, 8 }, { 33, 16 },
            { 34, 6 }, { 40, 15 }, { 41, 9 },
        };
        const TC4DXPortDesc *ports =
            sc->tc49 ? ports_tc49 : ports_tc4z;
        unsigned num_ports = sc->tc49 ? ARRAY_SIZE(ports_tc49) :
                                        ARRAY_SIZE(ports_tc4z);

        QEMU_BUILD_BUG_ON(ARRAY_SIZE(ports_tc4z) > TC4DX_MAX_PORTS);
        QEMU_BUILD_BUG_ON(ARRAY_SIZE(ports_tc49) > TC4DX_MAX_PORTS);
        s->num_ports = num_ports;
        for (i = 0; i < (int)num_ports; i++) {
            g_autofree char *name = g_strdup_printf("port%02u", ports[i].number);

            object_initialize_child(OBJECT(s), name, &s->native_port[i],
                                    TYPE_TC4X_PORT);
            dev = DEVICE(&s->native_port[i]);
            qdev_prop_set_uint16(dev, "pin-mask", (1u << ports[i].pads) - 1);
            if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) {
                return;
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0,
                           0xf003a000ULL + ports[i].number * 0x400);
            qdev_connect_gpio_out_named(dev, "alarm", 0,
                qdev_get_gpio_in_named(DEVICE(&s->smu), "sf", 400));
        }
    }

    dev = DEVICE(&s->ici);
    if (!sysbus_realize(SYS_BUS_DEVICE(dev), errp)) return;
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF000B000);
    /* Route each ICI output into the TC4x IR source bank.  Keeping this
     * connection in the SoC (rather than the test board) makes firmware-visible
     * inter-core requests follow the same ISP path as peripheral interrupts. */
    for (i = 0; i < TC4DX_MAX_CPUS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->ici), i,
            qdev_get_gpio_in_named(DEVICE(&s->ir), "irq", 720 + i));
    }
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->gate), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->gate), 0, 0xF000B400);
}

static void tc4dx_soc_realize(DeviceState *dev_soc, Error **errp)
{
    /* Build all native windows before updating the CPU/debug address spaces.
     * Commit on both success and an early realization error. Firmware loading
     * and guest execution happen after SoC realization has returned. */
    memory_region_transaction_begin();
    tc4dx_soc_realize_impl(dev_soc, errp);
    memory_region_transaction_commit();
}

static void tc4dx_soc_init(Object *obj)
{
    TC4DXSoCState *s = TC4DX_SOC(obj);

    qdev_init_gpio_in_named(DEVICE(s), tc4dx_reset_group, "reset-group", 4);
    qdev_init_gpio_in_named(DEVICE(s), tc4dx_application_reset,
                           "application-reset", 1);
    qdev_init_gpio_in_named(DEVICE(s), tc4dx_dma_debug_input, "dma-debug", 2);
    qdev_init_gpio_in_named(DEVICE(s), tc4dx_peripheral_init_done,
                            "peripheral-init-done", 1);
    qdev_init_gpio_in_named(DEVICE(s), tc4dx_permanent_reset,
                           "permanent-reset", 1);
    for (unsigned i = 0; i < TC4DX_MAX_CPUS; i++) {
        char *name = g_strdup_printf("tc4x-cpu%u", i);
        object_initialize_child(obj, name, &s->cpus[i], TYPE_TC4X_CPU);
        g_free(name);
    }
    object_initialize_child(obj, "ir", &s->ir, TYPE_TC4X_IR);
    object_initialize_child(obj, "clock", &s->clock, TYPE_TC4X_CLOCK);
    for (unsigned i = 0; i < TC4DX_MAX_ASCLIN; i++) {
        char *name = g_strdup_printf("asclin%u", i);
        object_initialize_child(obj, name, &s->asclin[i], TYPE_TC4X_ASCLIN);
        g_free(name);
    }
    if (!TC4DX_SOC_GET_CLASS(s)->tc4z) {
        for (unsigned i = 0; i < TC4DX_MAX_MCAN; i++) {
            g_autofree char *name = g_strdup_printf("mcan%u", i);
            object_initialize_child(obj, name, &s->mcan[i], TYPE_TRICORE_MCAN);
        }
        object_initialize_child(obj, "eth", &s->eth, TYPE_TRICORE_GETH);
    }
    object_initialize_child(obj, "leth", &s->leth, TYPE_TRICORE_LETH);
    if (TC4DX_SOC_GET_CLASS(s)->tc49) {
        object_initialize_child(obj, "leth1", &s->leth1, TYPE_TC4X_LETH);
    }
    /* These embedded children are realized below; initialize them here so
     * DEVICE() receives a valid QOM object during TC4x board startup. */
    object_initialize_child(obj, "dma", &s->dma, TYPE_TRICORE_DMA);
    object_initialize_child(obj, "port", &s->port, TYPE_TC4X_KIT_PORT);
    object_initialize_child(obj, "ici", &s->ici, TYPE_TRICORE_ICI);
    object_initialize_child(obj, "gate", &s->gate, TYPE_TRICORE_GATE);
    for (unsigned i = 0; i < 2; i++) {
        char *name = g_strdup_printf("eray%u", i);
        object_initialize_child(obj, name, &s->eray[i], TYPE_TRICORE_ERAY);
        g_free(name);
    }

    s->fosc = qdev_init_clock_in(DEVICE(s), "fosc", NULL, NULL, 0);
}

static void tc4dx_soc_unrealize(DeviceState *dev)
{
    TC4DXSoCState *s = TC4DX_SOC(dev);

    g_clear_pointer(&s->tc49_sparse_accesses, g_hash_table_unref);
    for (unsigned i = 0; i < ARRAY_SIZE(s->dmur_memdev); i++) {
        if (s->dmur_memdev[i]) {
            MemoryRegion *mr = host_memory_backend_get_memory(s->dmur_memdev[i]);

            memory_region_del_subregion(get_system_memory(),
                                        i ? &s->drram1 : &s->dflash);
            vmstate_unregister_ram(mr, dev);
            host_memory_backend_set_mapped(s->dmur_memdev[i], false);
        }
    }
}

static void tc4dx_soc_finalize(Object *obj)
{
    TC4DXSoCState *s = TC4DX_SOC(obj);

    if (s->lmu_memory.internal_as_initialized) {
        address_space_destroy(&s->lmu_memory.internal_as);
    }
}

static Property tc4dx_soc_props[] = {
    DEFINE_PROP_BOOL("watchdog-boot-firmware", TC4DXSoCState,
                     watchdog_boot_firmware, true),
    DEFINE_PROP_BOOL("e52141", TC4DXSoCState, e52141, false),
    DEFINE_PROP_LINK("canbus", TC4DXSoCState, canbus,
                     TYPE_CAN_BUS, CanBusState *),
    DEFINE_PROP_LINK("dmur0-memdev", TC4DXSoCState, dmur_memdev[0],
                     TYPE_MEMORY_BACKEND, HostMemoryBackend *),
    DEFINE_PROP_LINK("dmur1-memdev", TC4DXSoCState, dmur_memdev[1],
                     TYPE_MEMORY_BACKEND, HostMemoryBackend *),
};

static void tc4dx_soc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = tc4dx_soc_realize;
    dc->unrealize = tc4dx_soc_unrealize;
    device_class_set_props_n(dc, tc4dx_soc_props,
                             ARRAY_SIZE(tc4dx_soc_props));
}

static void tc4d7_soc_class_init(ObjectClass *oc, const void *data)
{
    TC4DXSoCClass *sc = TC4DX_SOC_CLASS(oc);

    sc->name         = "tc4dx-soc";
}

static void tc4z_soc_class_init(ObjectClass *oc, const void *data)
{
    TC4DXSoCClass *sc = TC4DX_SOC_CLASS(oc);

    sc->name = "tc4z-soc";
    sc->tc4z = true;
}

static void tc49_soc_class_init(ObjectClass *oc, const void *data)
{
    TC4DXSoCClass *sc = TC4DX_SOC_CLASS(oc);

    sc->name = "tc49-soc";
    sc->tc4z = true;
    sc->tc49 = true;
}

static const TypeInfo tc4dx_soc_types[] = {
    {
        .name = "tc4z-soc",
        .parent = TYPE_TC4DX_SOC,
        .class_init = tc4z_soc_class_init,
    },
    {
        .name = "tc49-soc",
        .parent = TYPE_TC4DX_SOC,
        .class_init = tc49_soc_class_init,
    },
    {
        .name = "tc4d7-soc",
        .parent = TYPE_TC4DX_SOC,
        .class_init = tc4d7_soc_class_init,
    },
    {
        .name = TYPE_TC4DX_SOC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(TC4DXSoCState),
        .instance_init = tc4dx_soc_init,
        .instance_finalize = tc4dx_soc_finalize,
        .class_size = sizeof(TC4DXSoCClass),
        .class_init = tc4dx_soc_class_init,
        .abstract = true,
    },
};

DEFINE_TYPES(tc4dx_soc_types)
