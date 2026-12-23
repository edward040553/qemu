#include "qemu/osdep.h"
#include CONFIG_DEVICES
#include "qemu/timer.h"
#include "exec/cpu-interrupt.h"
#include "exec/cputlb.h"
#include "hw/intc/tc4x_ir.h"
#include "qemu/bitops.h"
#include "qemu/plugin.h"
#include "qemu/log.h"
#include "qemu/typedefs.h"
#include "system/tc4x_timeline.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/getpc.h"
#include "cpu-qom.h"
#include "cpu.h"
#include "fields.h"
#include "boot-failure-trace.h"

uint32_t tc4x_target_read_u32(CPUState *cs, uint32_t addr)
{
    return cpu_ldl_le_data(&TRICORE_CPU(cs)->env, addr);
}

static bool tricore_cpu_interruptable(CPUTriCoreState *env)
{
    if (icr_get_ie(env) &&
        extract32(env->ICR, 16, 8) > extract32(env->ICR, 0, 8)) {
        return true;
    }
    return false;
}

static bool irq_entry_stats_enabled;
static uint64_t irq_entry_stats_count;
static uint64_t irq_entry_stats_cpu_ns;
static uint64_t irq_entry_stats_wall_ns;

static int64_t irq_entry_stats_clock(clockid_t clock_id)
{
    struct timespec now;

    clock_gettime(clock_id, &now);
    return (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
}

static void irq_entry_stats_dump(void)
{
    if (irq_entry_stats_enabled && irq_entry_stats_count) {
        fprintf(stderr,
                "IRQENTRY count=%" PRIu64 " cpu_ns=%" PRIu64
                " wall_ns=%" PRIu64 " cpu_per=%" PRIu64 "\n",
                irq_entry_stats_count, irq_entry_stats_cpu_ns,
                irq_entry_stats_wall_ns,
                irq_entry_stats_cpu_ns / irq_entry_stats_count);
    }
}

static void __attribute__((constructor)) irq_entry_stats_init(void)
{
    irq_entry_stats_enabled = getenv("TC4X_IRQ_ENTRY_STATS") != NULL;
    if (irq_entry_stats_enabled) {
        atexit(irq_entry_stats_dump);
    }
}

static void tricore_cpu_do_interrupt_stats(CPUState *cs)
{
    int64_t cpu_start, wall_start;

    if (!irq_entry_stats_enabled) {
        tricore_cpu_do_interrupt(cs);
        return;
    }
    cpu_start = irq_entry_stats_clock(CLOCK_THREAD_CPUTIME_ID);
    wall_start = irq_entry_stats_clock(CLOCK_MONOTONIC);
    tricore_cpu_do_interrupt(cs);
    irq_entry_stats_cpu_ns +=
        irq_entry_stats_clock(CLOCK_THREAD_CPUTIME_ID) - cpu_start;
    irq_entry_stats_wall_ns += irq_entry_stats_clock(CLOCK_MONOTONIC) -
                               wall_start;
    irq_entry_stats_count++;
}

void tricore_cpu_do_interrupt(CPUState *cs)
{
    ArchCPU *cpu = TRICORE_CPU(cs);
    CPUArchState *env = &cpu->env;
    uint64_t last_pc = env->PC;
    uint32_t temp_FCX = env->FCX;
    uint32_t old_psw = env->PSW;
    uint32_t pipn = tricore_field_get(env->ICR, MASK_ICR_PIPN);
    uint16_t irq_id = cpu->ir ?
        FIELD_EX32(cpu->ir->lwsr[cs->cpu_index], LWSR, ID) : 0;
    const uint64_t pie_mask = tricore_has_feature(env, TRICORE_FEATURE_161) ?
                                  R_PCXI_PIE_161_MASK :
                                  R_PCXI_PIE_13_MASK;
    const uint64_t pcpn_mask = tricore_has_feature(env, TRICORE_FEATURE_161) ?
                                   R_PCXI_PCPN_161_MASK :
                                   R_PCXI_PCPN_13_MASK;
    const uint64_t ie_mask = tricore_has_feature(env, TRICORE_FEATURE_161) ?
                                 R_ICR_IE_161_MASK :
                                 R_ICR_IE_13_MASK;
    const uint64_t ul_mask = tricore_has_feature(env, TRICORE_FEATURE_161) ?
                                 R_PCXI_UL_161_MASK :
                                 R_PCXI_UL_13_MASK;

    if (cs->exception_index > EXCP_IRQ) {
        cpu_abort(cs, "Unhandled exception 0x%x\n", cs->exception_index);
        return;
    }

    if (cs->exception_index != EXCP_IRQ || !temp_FCX) {
        tricore_boot_failure_trace(cs, "exception-entry", 0);
    }

    if (tricore_memtrace_pc(env->PC)) {
        tricore_memtrace_irq(env, env->PC, irq_id);
    }
    tricore_diagnostic_irq_rt_boundary(env, false);

    /* Exception entry starts outside any previously translated access. */
    env->csa_access = false;

    /* Exhaustion is detected before attempting to store a context at zero. */
    if (temp_FCX == 0) {
        cs->exception_index = EXCP_CTX_MNG;
        env->tin = TIN3_FCU;
    }
    bool fcu = cs->exception_index == EXCP_CTX_MNG && env->tin == TIN3_FCU;
    if (cs->exception_index != EXCP_IRQ) {
        /*
         * Keep trap records available to the bounded customer diagnostic
         * channel. CPU_LOG_INT also emits high-volume IRQ-router traffic;
         * guest_errors captures the exception without enabling that stream.
         */
        qemu_log_mask(CPU_LOG_INT | LOG_GUEST_ERROR,
                      "tricore: CPU%d trap class=%d TIN=%u PC=%08x FCX=%08x\n",
                      cs->cpu_index, cs->exception_index, env->tin,
                      env->PC, env->FCX);
    }
    else {
        qemu_log_mask(CPU_LOG_INT,
                      "tricore: CPU%d irq src=%u pipn=%u vector=%08x PC=%08x ICR=%08x PSW=%08x LWSR=%08x\n",
                      cs->cpu_index, irq_id, pipn,
                      (env->BIV & 0xFFFFFFFEu) |
                      (((env->BIV & MASK_BIV_VSS) == 0) ? pipn << 5 :
                                                          pipn << 3),
                      env->PC, env->ICR, env->PSW,
                      cpu->ir ? cpu->ir->lwsr[cs->cpu_index] : 0);
    }

    tricore_task_exception_enter(env, fcu ? 0 : temp_FCX & 0xfffff,
                                 cs->exception_index, irq_id);

    /* Only FCU suppresses the upper-context save. */
    if (!fcu) {
        uint32_t ea = ((env->FCX & MASK_FCX_FCXS) << 12) +
                      ((env->FCX & MASK_FCX_FCXO) << 6);

        uint32_t new_FCX;

        env->csa_access = tricore_has_feature(env, TRICORE_FEATURE_18);
        new_FCX = cpu_ldl_le_data(env, ea);

        /* Exception entry runs outside translated code at an I/O boundary. */
        tricore_save_context_upper(env, ea, 0);
        env->csa_access = false;
        env->PCXI = (temp_FCX & 0xFFFFF) | ul_mask;
        env->FCX = new_FCX;
        env->gpr_a[11] =
            cs->exception_index == EXCP_SYSCALL ? env->PC + 4 : env->PC;
    }

    env->gpr_d[15] = cs->exception_index == EXCP_IRQ ? 0 : env->tin;
    env->gpr_a[10] = psw_read(env) & MASK_PSW_IS ? env->gpr_a[10] : env->ISP;
    env->PSW |= MASK_PSW_IS;
    env->PSW = tricore_field_set(env->PSW, MASK_PSW_IO, TRICORE_PRIV_SM);
    env->PSW = tricore_field_set(env->PSW, MASK_PSW_PRS, 0);
    env->PSW = tricore_field_set(env->PSW, MASK_PSW_PRS2, 0);
    env->PSW = tricore_field_set(env->PSW, MASK_PSW_CDC, 0);
    env->PSW = tricore_field_set(env->PSW, MASK_PSW_CDE, 1);
    if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
        uint32_t safety = cs->exception_index == EXCP_IRQ ?
                          MASK_CORECON_IS : MASK_CORECON_TS;

        env->PSW = tricore_field_set(env->PSW, MASK_PSW_S, !!(env->SYSCON & safety));
    } else {
        env->PSW = tricore_field_set(env->PSW, MASK_PSW_S,
                             !!(env->SYSCON & MASK_SYSCON_IS));
    }
    env->PSW = tricore_field_set(env->PSW, MASK_PSW_GW, 0);
    if (tricore_has_feature(env, TRICORE_FEATURE_18) &&
        ((old_psw ^ env->PSW) & TRICORE_PSW_ATTR_MASK)) {
        tricore_diag_psw(env, old_psw, env->PSW);
        tricore_psw_tlb_flush(env);
    }

    uint32_t ie = tricore_field_get(env->ICR, ie_mask);
    env->ICR = tricore_field_set(env->ICR, ie_mask, 0);

    /* Skip PCXI update if it's an FCU trap */
    if (!fcu) {
        env->PCXI = tricore_field_set(env->PCXI, pie_mask, ie);
        env->PCXI =
            tricore_field_set(env->PCXI, pcpn_mask, tricore_field_get(env->ICR, MASK_ICR_CCPN));
    }
    /* Update ICR.CCPN if it's an IRQ */
    if (cs->exception_index == EXCP_IRQ) {
        env->ICR = tricore_field_set(env->ICR, MASK_ICR_CCPN,
                             tricore_field_get(env->ICR, MASK_ICR_PIPN));
    }

    /* Calculate the next PC */
    if (cs->exception_index == EXCP_IRQ) {
        uint32_t v_offset =
            (env->BIV & MASK_BIV_VSS) == 0 ? pipn << 5 : pipn << 3;
        env->PC = (env->BIV & 0xFFFFFFFE) | v_offset;

    } else {
        env->PC = (env->BTV & 0xFFFFFFFE) | (cs->exception_index << 5);
    }

    if (cs->exception_index == EXCP_IRQ) {
#ifdef CONFIG_TC4DX_SOC
        tc4x_ir_irq_acknowledge(cpu->ir, irq_id, cs->cpu_index);
#endif
        tricore_diagnostic_irq_request_begin(env, irq_id);
        tricore_diagnostic_irq_rt_boundary(env, true);
        qemu_plugin_vcpu_interrupt_cb(cs, last_pc);
    } else {
        qemu_plugin_vcpu_exception_cb(cs, last_pc);
    }
    /* Raise a trap if context list is depleted */
    if (!fcu && temp_FCX == env->LCX) {
        tricore_raise_exception(env, TRAPC_CTX_MNG, TIN3_FCD, 0);
    }
}

bool tricore_cpu_exec_interrupt(CPUState *cs, int interrupt_request)
{
    ArchCPU *cpu = TRICORE_CPU(cs);
    CPUArchState *env = &cpu->env;

    if (!tricore_has_feature(env, TRICORE_FEATURE_18)) {
        return tricore_legacy_interrupt(cs, interrupt_request);
    }
    if (cpu->boot_halted || cpu->reset_held) {
        return false;
    }
    /* Called outside translated code with the BQL held. No TCG register
     * writeback can overwrite a newly published router priority here. */
    env->ICR = tricore_cpu_icr_read(env);
    /* Non-maskable traps precede normal interrupts (TC1.8 table 11). */
    if (interrupt_request & CPU_INTERRUPT_NMI) {
        if (tricore_has_feature(env, TRICORE_FEATURE_18)) {
            cpu_reset_interrupt(cs, CPU_INTERRUPT_NMI);
        }
        cs->exception_index = EXCP_NMI;
        env->tin = TIN7_NMI;
        tricore_cpu_do_interrupt_stats(cs);
        return true;
    }
    if (interrupt_request & CPU_INTERRUPT_DAE) {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_DAE);
        cs->exception_index = TRAPC_SYSBUS;
        env->tin = TIN4_DAE;
        tricore_cpu_do_interrupt_stats(cs);
        return true;
    }
    if ((interrupt_request & CPU_INTERRUPT_TAE) && tricore_tps_take(cpu)) {
        cs->exception_index = TRAPC_SYSBUS;
        env->tin = TIN4_TAE;
        tricore_cpu_do_interrupt_stats(cs);
        return true;
    }
    if (interrupt_request & CPU_INTERRUPT_HARD) {
        if (tricore_cpu_interruptable(env)) {
            cs->exception_index = EXCP_IRQ;
            tricore_cpu_do_interrupt_stats(cs);
            return true;
        }
    }
    return false;
}
#include "system/tc4x_irq_window_diag.h"
#ifdef CONFIG_LINUX
#include <sys/resource.h>
#endif
/* Isolated observer. No guest state, timer or scheduling changes. */
typedef struct IrqWindowEvent {
    int64_t host, cpu;
    uint64_t argument;
    unsigned kind;
} IrqWindowEvent;
typedef struct IrqWindowSched {
    uint64_t runtime, runqueue, slices;
    int64_t voluntary, involuntary;
    bool valid;
} IrqWindowSched;

/* Linux counters separate runnable wait from other non-running time.
 * Sample only at the two window boundaries. No policy or affinity changes. */
static IrqWindowSched irq_window_sched(void)
{
    IrqWindowSched s = { 0 };
#ifdef CONFIG_LINUX
    static __thread int fd = -1;
    char buf[160];
    ssize_t n;
    struct rusage usage;
    if (fd < 0) { fd = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC); }
    n = fd >= 0 ? pread(fd, buf, sizeof(buf) - 1, 0) : -1;
    if (n > 0 && getrusage(RUSAGE_THREAD, &usage) == 0) {
        buf[n] = 0;
        s.valid = sscanf(buf, "%" SCNu64 " %" SCNu64 " %" SCNu64,
                         &s.runtime, &s.runqueue, &s.slices) == 3;
        s.voluntary = usage.ru_nvcsw;
        s.involuntary = usage.ru_nivcsw;
    }
#endif
    return s;
}

typedef struct IrqWindowSample {
    unsigned used, overflow, source, pending;
    uint64_t sequence;
    IrqWindowEvent events[64];
    IrqWindowSched start_sched, end_sched;
} IrqWindowSample;
bool tc4x_irq_window_is_enabled;
static bool irq_window_light;
static struct {
    bool active;
    unsigned good, bad;
    uint64_t total, interrupted;
    IrqWindowSample live, samples[10];
} irq_windows[8];

static void irq_window_dump(void)
{
    for (unsigned c = 0; c < 8; c++) {
        if (!irq_windows[c].total) { continue; }
        fprintf(stderr, "IRQWINDOWCOUNT core=%u total=%" PRIu64
                " interrupted=%" PRIu64 " active=%u good=%u bad=%u\n",
                c, irq_windows[c].total, irq_windows[c].interrupted,
                irq_windows[c].active, irq_windows[c].good, irq_windows[c].bad);
        for (unsigned n = 0; n < 10; n++) {
            IrqWindowSample *s = &irq_windows[c].samples[n];
            if (!s->used) { continue; }
            fprintf(stderr, "IRQWINDOW core=%u sample=%u seq=%" PRIu64
                    " source=%u pending=%u overflow=%u events=%u\n",
                    c, n, s->sequence, s->source, s->pending, s->overflow, s->used);
            fprintf(stderr, "IRQWINDOWSCHED core=%u sample=%u valid=%u"
                    " runtime_begin=%" PRIu64 " runtime_end=%" PRIu64
                    " queue_begin=%" PRIu64 " queue_end=%" PRIu64
                    " slices_begin=%" PRIu64 " slices_end=%" PRIu64
                    " voluntary_begin=%" PRId64 " voluntary_end=%" PRId64
                    " involuntary_begin=%" PRId64 " involuntary_end=%" PRId64 "\n",
                    c, n, s->start_sched.valid && s->end_sched.valid,
                    s->start_sched.runtime, s->end_sched.runtime,
                    s->start_sched.runqueue, s->end_sched.runqueue,
                    s->start_sched.slices, s->end_sched.slices,
                    s->start_sched.voluntary, s->end_sched.voluntary,
                    s->start_sched.involuntary, s->end_sched.involuntary);
            for (unsigned j = 0; j < s->used; j++) {
                IrqWindowEvent *e = &s->events[j];
                fprintf(stderr, "IRQWINDOWEVENT core=%u sample=%u event=%u"
                        " kind=%u argument=%" PRIx64 " host=%" PRId64
                        " cpu=%" PRId64 "\n", c, n, j, e->kind,
                        e->argument, e->host, e->cpu);
            }
        }
    }
}

static void __attribute__((constructor)) irq_window_init(void)
{
    tc4x_irq_window_is_enabled = getenv("TC4X_IRQ_WINDOW") != NULL;
    irq_window_light = getenv("TC4X_IRQ_WINDOW_LIGHT") != NULL;
    if (tc4x_irq_window_is_enabled) { atexit(irq_window_dump); }
}

void tc4x_irq_window_event(unsigned kind, uint64_t argument)
{
    IrqWindowSample *s;
    IrqWindowEvent *e;
    struct timespec ts;
    unsigned c;
    if (!tc4x_irq_window_is_enabled || !current_cpu ||
        current_cpu->cpu_index >= 8) {
        return;
    }
    c = current_cpu->cpu_index;
    if (!irq_windows[c].active) { return; }
    s = &irq_windows[c].live;
    if (s->used == ARRAY_SIZE(s->events)) { s->overflow++; return; }
    e = &s->events[s->used++];
    e->kind = kind;
    e->argument = argument;
    e->host = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (!irq_window_light || kind == 1 || kind == 2) {
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        e->cpu = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    } else {
        e->cpu = -1; /* Not sampled; never interpret as thread time. */
    }
}

void tc4x_irq_window_begin(unsigned source)
{
    unsigned c;
    if (!tc4x_irq_window_is_enabled || !current_cpu ||
        current_cpu->cpu_index >= 3) {
        return;
    }
    c = current_cpu->cpu_index;
    if (source != 10 + c * 16 || irq_windows[c].bad >= 8) { return; }
    irq_windows[c].interrupted += irq_windows[c].active;
    irq_windows[c].active = true;
    irq_windows[c].live = (IrqWindowSample) {
        .source = source, .sequence = ++irq_windows[c].total,
    };
    if (!irq_window_light) {
        irq_windows[c].live.start_sched = irq_window_sched();
    }
    tc4x_irq_window_event(1, source);
}

void tc4x_irq_window_end(unsigned source, bool pending)
{
    unsigned c, n;
    if (!tc4x_irq_window_is_enabled || !current_cpu ||
        current_cpu->cpu_index >= 3) {
        return;
    }
    c = current_cpu->cpu_index;
    if (!irq_windows[c].active || irq_windows[c].live.source != source) { return; }
    tc4x_irq_window_event(2, pending);
    if (!irq_window_light) {
        irq_windows[c].live.end_sched = irq_window_sched();
    }
    irq_windows[c].active = false;
    if (pending) {
        n = 2 + irq_windows[c].bad++;
    } else if (irq_windows[c].good < 2) {
        n = irq_windows[c].good++;
    } else {
        return;
    }
    irq_windows[c].live.pending = pending;
    irq_windows[c].samples[n] = irq_windows[c].live;
}
