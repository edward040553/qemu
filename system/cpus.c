/*
 * QEMU System Emulator
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qemu/trace-clock.h"
#ifdef CONFIG_LINUX
#include <sys/resource.h>
#endif
#include "system/tc4x_irq_window_diag.h"
#include "qemu/coroutine-tls.h"
#include "qapi/error.h"
#include "exec/gdbstub.h"
#include "accel/accel-cpu-ops.h"
#include "system/hw_accel.h"
#include "exec/cpu-common.h"
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "qemu/plugin.h"
#include "system/cpus.h"
#include "qemu/guest-random.h"
#include "system/physmem.h"
#include "system/replay.h"
#include "system/runstate.h"
#include "system/cpu-timers.h"
#include "system/whpx.h"
#include "hw/core/boards.h"
#include "hw/core/hw-error.h"
#include "trace.h"

#ifdef CONFIG_LINUX

#include <sys/prctl.h>

#ifndef PR_MCE_KILL
#define PR_MCE_KILL 33
#endif

#ifndef PR_MCE_KILL_SET
#define PR_MCE_KILL_SET 1
#endif

#ifndef PR_MCE_KILL_EARLY
#define PR_MCE_KILL_EARLY 1
#endif

#endif /* CONFIG_LINUX */

/* The Big QEMU Lock (BQL) */
static QemuMutex bql;

/*
 * The chosen accelerator is supposed to register this.
 */
static const AccelOpsClass *cpus_accel;

bool cpu_is_stopped(const CPUState *cpu)
{
    return cpu->stopped || !runstate_is_running();
}

bool cpu_work_list_empty(const CPUState *cpu)
{
    return QSIMPLEQ_EMPTY_ATOMIC(&cpu->work_list);
}

bool cpu_thread_is_idle(CPUState *cpu)
{
    if (cpu->stop || !cpu_work_list_empty(cpu)) {
        return false;
    }
    if (cpu_is_stopped(cpu)) {
        return true;
    }
    if (!cpu->halted || cpu_has_work(cpu)) {
        return false;
    }
    if (cpus_accel->cpu_thread_is_idle) {
        return cpus_accel->cpu_thread_is_idle(cpu);
    }
    return true;
}

bool all_cpu_threads_idle(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        if (!cpu_thread_is_idle(cpu)) {
            return false;
        }
    }
    return true;
}

/***********************************************************/
void hw_error(const char *fmt, ...)
{
    va_list ap;
    CPUState *cpu;

    va_start(ap, fmt);
    fprintf(stderr, "qemu: hardware error: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    CPU_FOREACH(cpu) {
        fprintf(stderr, "CPU #%d:\n", cpu->cpu_index);
        cpu_dump_state(cpu, stderr, CPU_DUMP_FPU);
    }
    va_end(ap);
    abort();
}

void cpu_synchronize_all_states(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        cpu_synchronize_state(cpu);
    }
}

void cpu_synchronize_all_post_reset(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        cpu_synchronize_post_reset(cpu);
    }
}

void cpu_synchronize_all_post_init(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        cpu_synchronize_post_init(cpu);
    }
}

void cpu_synchronize_all_pre_loadvm(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        cpu_synchronize_pre_loadvm(cpu);
    }
}

void cpu_synchronize_state(CPUState *cpu)
{
    if (cpus_accel->synchronize_state) {
        cpus_accel->synchronize_state(cpu);
    }
}

void cpu_synchronize_post_reset(CPUState *cpu)
{
    if (cpus_accel->synchronize_post_reset) {
        cpus_accel->synchronize_post_reset(cpu);
    }
}

void cpu_synchronize_post_init(CPUState *cpu)
{
    if (cpus_accel->synchronize_post_init) {
        cpus_accel->synchronize_post_init(cpu);
    }
}

void cpu_synchronize_pre_loadvm(CPUState *cpu)
{
    if (cpus_accel->synchronize_pre_loadvm) {
        cpus_accel->synchronize_pre_loadvm(cpu);
    }
}

bool cpus_are_resettable(void)
{
    if (cpus_accel->cpus_are_resettable) {
        return cpus_accel->cpus_are_resettable();
    }
    return true;
}

void cpu_exec_reset_hold(CPUState *cpu)
{
    if (cpus_accel->cpu_reset_hold) {
        cpus_accel->cpu_reset_hold(cpu);
    }
}

int64_t cpus_get_virtual_clock(void)
{
    /*
     * XXX
     *
     * need to check that cpus_accel is not NULL, because qcow2 calls
     * qemu_get_clock_ns(CLOCK_VIRTUAL) without any accel initialized and
     * with ticks disabled in some io-tests:
     * 030 040 041 060 099 120 127 140 156 161 172 181 191 192 195 203 229 249 256 267
     *
     * is this expected?
     *
     * XXX
     */
    if (cpus_accel && cpus_accel->get_virtual_clock) {
        return cpus_accel->get_virtual_clock();
    }
    return cpu_get_clock();
}

/*
 * Signal the new virtual time to the accelerator. This is only needed
 * by accelerators that need to track the changes as we warp time.
 */
void cpus_set_virtual_clock(int64_t new_time)
{
    if (cpus_accel && cpus_accel->set_virtual_clock) {
        cpus_accel->set_virtual_clock(new_time);
    }
}

/*
 * return the time elapsed in VM between vm_start and vm_stop.  Unless
 * icount is active, cpus_get_elapsed_ticks() uses units of the host CPU cycle
 * counter.
 */
int64_t cpus_get_elapsed_ticks(void)
{
    if (cpus_accel->get_elapsed_ticks) {
        return cpus_accel->get_elapsed_ticks();
    }
    return cpu_get_ticks();
}

void cpu_set_interrupt(CPUState *cpu, int mask)
{
    /* Pairs with cpu_test_interrupt(). */
    qatomic_or(&cpu->interrupt_request, mask);
}

void generic_handle_interrupt(CPUState *cpu, int mask)
{
    cpu_set_interrupt(cpu, mask);

    if (!qemu_cpu_is_self(cpu)) {
        qemu_cpu_kick(cpu);
    }
}

void cpu_interrupt(CPUState *cpu, int mask)
{
    g_assert(bql_locked());

    cpus_accel->handle_interrupt(cpu, mask);
}

bool cpu_can_run(const CPUState *cpu)
{
    if (cpu->stop) {
        return false;
    }
    if (cpu_is_stopped(cpu)) {
        return false;
    }
    return true;
}

void cpu_handle_guest_debug(CPUState *cpu)
{
    if (replay_running_debug()) {
        if (!cpu_single_stepping(cpu)) {
            /*
             * Report about the breakpoint and
             * make a single step to skip it
             */
            replay_breakpoint();
            cpu_single_step(cpu, SSTEP_ENABLE);
        } else {
            cpu_single_step(cpu, 0);
        }
    } else {
        gdb_set_stop_cpu(cpu);
        qemu_system_debug_request();
        cpu->stopped = true;
    }
}

#ifdef CONFIG_LINUX
static void sigbus_reraise(void)
{
    sigset_t set;
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_DFL;
    if (!sigaction(SIGBUS, &action, NULL)) {
        raise(SIGBUS);
        sigemptyset(&set);
        sigaddset(&set, SIGBUS);
        pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    }
    perror("Failed to re-raise SIGBUS!");
    abort();
}

static void sigbus_handler(int n, siginfo_t *siginfo, void *ctx)
{
    if (siginfo->si_code != BUS_MCEERR_AO && siginfo->si_code != BUS_MCEERR_AR) {
        sigbus_reraise();
    }

    if (current_cpu) {
        /* Called asynchronously in VCPU thread.  */
        if (kvm_on_sigbus_vcpu(current_cpu, siginfo->si_code, siginfo->si_addr)) {
            sigbus_reraise();
        }
    } else {
        /* Called synchronously (via signalfd) in main thread.  */
        if (kvm_on_sigbus(siginfo->si_code, siginfo->si_addr)) {
            sigbus_reraise();
        }
    }
}

static void qemu_init_sigbus(void)
{
    struct sigaction action;

    /*
     * ALERT: when modifying this, take care that SIGBUS forwarding in
     * qemu_prealloc_mem() will continue working as expected.
     */
    memset(&action, 0, sizeof(action));
    action.sa_flags = SA_SIGINFO;
    action.sa_sigaction = sigbus_handler;
    sigaction(SIGBUS, &action, NULL);

    prctl(PR_MCE_KILL, PR_MCE_KILL_SET, PR_MCE_KILL_EARLY, 0, 0);
}
#else /* !CONFIG_LINUX */
static void qemu_init_sigbus(void)
{
}
#endif /* !CONFIG_LINUX */

static QemuThread io_thread;

/* cpu creation */
static QemuCond qemu_cpu_cond;
/* system init */
static QemuCond qemu_pause_cond;

static void bql_observe_init(void);

void qemu_init_cpu_loop(void)
{
    qemu_init_sigbus();
    qemu_cond_init(&qemu_cpu_cond);
    qemu_cond_init(&qemu_pause_cond);
#ifdef __linux__
    qemu_mutex_init_bql_diagnostic(&bql);
#else
    qemu_mutex_init(&bql);

#endif

    bql_observe_init();
    qemu_thread_get_self(&io_thread);
}

void run_on_cpu(CPUState *cpu, run_on_cpu_func func, run_on_cpu_data data)
{
    do_run_on_cpu(cpu, func, data, &bql);
}

static void qemu_cpu_stop(CPUState *cpu, bool exit)
{
    g_assert(qemu_cpu_is_self(cpu));
    cpu->stop = false;
    cpu->stopped = true;
    if (exit) {
        cpu_exit(cpu);
    }
    qemu_cond_broadcast(&qemu_pause_cond);
}

void qemu_process_cpu_events_common(CPUState *cpu)
{
    qatomic_set_mb(&cpu->thread_kicked, false);
    if (cpu->stop) {
        qemu_cpu_stop(cpu, false);
    }
    process_queued_cpu_work(cpu);
}

void qemu_process_cpu_events(CPUState *cpu)
{
    bool slept = false;

    qatomic_set(&cpu->exit_request, false);
    while (cpu_thread_is_idle(cpu)) {
        if (!slept) {
            slept = true;
            qemu_plugin_vcpu_idle_cb(cpu);
        }
        qemu_cond_wait(cpu->halt_cond, &bql);
    }
    if (slept) {
        qemu_plugin_vcpu_resume_cb(cpu);
    }

    qemu_process_cpu_events_common(cpu);
}

void cpus_kick_thread(CPUState *cpu)
{
    if (qatomic_read(&cpu->thread_kicked)) {
        return;
    }
    qatomic_set(&cpu->thread_kicked, true);

#ifndef _WIN32
    int err = pthread_kill(cpu->thread->thread, SIG_IPI);
    if (err && err != ESRCH) {
        fprintf(stderr, "qemu:%s: %s", __func__, strerror(err));
        exit(1);
    }
#else
    qemu_sem_post(&cpu->sem);
#endif
}

void qemu_cpu_kick(CPUState *cpu)
{
    qemu_cond_broadcast(cpu->halt_cond);
    if (cpus_accel->kick_vcpu_thread) {
        cpus_accel->kick_vcpu_thread(cpu);
    } else { /* default */
        cpus_kick_thread(cpu);
    }
}

void qemu_cpu_kick_self(void)
{
    assert(current_cpu);
    cpus_kick_thread(current_cpu);
}

bool qemu_cpu_is_self(CPUState *cpu)
{
    return qemu_thread_is_self(cpu->thread);
}

bool qemu_in_vcpu_thread(void)
{
    return current_cpu && qemu_cpu_is_self(current_cpu);
}

QEMU_DEFINE_STATIC_CO_TLS(bool, bql_locked)

bool mutex_is_bql(QemuMutex *mutex)
{
    return mutex == &bql;
}

static void bql_observe_status(bool locked);

void bql_update_status(bool locked)
{
    /* This function should only be used when an update happened.. */
    assert(bql_locked() != locked);
    set_bql_locked(locked);
    bql_observe_status(locked);
}

static uint32_t bql_unlock_blocked;

void bql_block_unlock(bool increase)
{
    uint32_t new_value;

    assert(bql_locked());

    /* check for overflow! */
    new_value = bql_unlock_blocked + increase - !increase;
    assert((new_value > bql_unlock_blocked) == increase);
    bql_unlock_blocked = new_value;
}

bool bql_locked(void)
{
    return get_bql_locked();
}

bool qemu_in_main_thread(void)
{
    return bql_locked();
}

void rust_bql_mock_lock(void)
{
    error_report("This function should be used only from tests");
    abort();
}

/*
 * The BQL is taken from so many places that it is worth profiling the
 * callers directly, instead of funneling them all through a single function.
 */

/* Bounded diagnostic only. Record lock owners and waiters without changing
 * locking, host priorities, virtual time or guest state. Cond-wait releases
 * are recorded separately, so sleeping is never counted as lock ownership. */
typedef struct BqlObservation {
    int64_t begin, end;
    const char *file;
    int line, core;
    char kind;
} BqlObservation;
static BqlObservation bql_observations[4096];
static unsigned bql_observation_count;
typedef struct BqlAggregate {
    const char *file;
    int64_t wait_sum, wait_max;
    uint64_t count;
    int line, core;
    char kind;
} BqlAggregate;
static BqlAggregate bql_aggregates[4096];
static unsigned bql_aggregate_count;
static int64_t bql_observation_origin;
static int64_t bql_observation_min_ns = 100000;
static bool bql_observation_enabled;
static unsigned bql_spin_count;
static unsigned bql_spin_cpu_mask = 1;
static unsigned bql_spin_stride = 1;
static uint64_t bql_spin_successes;
static uint64_t bql_spin_failures;
static __thread int64_t bql_hold_begin;
static __thread int64_t bql_wait_begin;
static __thread const char *bql_wait_file;
static __thread int bql_wait_line;
static __thread const char *bql_hold_file;
static __thread int bql_hold_line;

static void bql_observe_aggregate(char kind, int64_t duration,
                                  const char *file, int line, int core)
{
    BqlAggregate *row = NULL;
    unsigned i;

    for (i = 0; i < bql_aggregate_count; i++) {
        BqlAggregate *candidate = &bql_aggregates[i];
        if (candidate->kind == kind && candidate->core == core &&
            candidate->line == line && candidate->file == file) {
            row = candidate;
            break;
        }
    }
    if (!row) {
        if (bql_aggregate_count == ARRAY_SIZE(bql_aggregates)) {
            return;
        }
        row = &bql_aggregates[bql_aggregate_count++];
        *row = (BqlAggregate) {
            .file = file, .line = line, .core = core, .kind = kind,
        };
    }
    row->count++;
    row->wait_sum += duration;
    row->wait_max = MAX(row->wait_max, duration);
}

static void bql_observe(char kind, int64_t begin, int64_t end,
                        const char *file, int line)
{
    BqlObservation *r;
    int core = current_cpu ? current_cpu->cpu_index : -1;

    if (!begin || end - begin < bql_observation_min_ns ||
        begin - bql_observation_origin < 20000000000LL ||
        begin - bql_observation_origin > 100000000000LL) {
        return;
    }
    bql_observe_aggregate(kind, end - begin, file, line, core);
    r = &bql_observations[bql_observation_count++ %
                          ARRAY_SIZE(bql_observations)];
    *r = (BqlObservation) { .begin = begin, .end = end, .file = file,
                           .line = line,
                           .core = core,
                           .kind = kind };
}

static void bql_observe_acquired(int64_t wait, const char *file, int line)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    bql_observe('W', wait, now, file, line);
    bql_hold_begin = now;
    bql_hold_file = file;
    bql_hold_line = line;
}

static void bql_observe_release(void)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    bql_observe('H', bql_hold_begin, now, bql_hold_file, bql_hold_line);
    bql_hold_begin = 0;
}

/* The low-level status hook includes direct condition waits in the CPU
 * halt path and run_on_cpu(), which bypass the public wait wrapper. */
static void bql_observe_status(bool locked)
{
    if (!bql_observation_enabled) { return; }
    if (locked) {
        bql_observe_acquired(bql_wait_begin,
                            bql_wait_begin ? bql_wait_file : "condition-or-direct-acquire",
                            bql_wait_begin ? bql_wait_line : 0);
        bql_wait_begin = 0;
    } else {
        bql_observe_release();
        bql_wait_begin = 0;
    }
}

static void bql_observe_dump(void)
{
    unsigned count = MIN(bql_observation_count,
                         ARRAY_SIZE(bql_observations));
    fprintf(stderr, "BQLOWNERS total=%u kept=%u origin=%" PRId64 "\n",
            bql_observation_count, count, bql_observation_origin);
    for (unsigned i = 0; i < bql_aggregate_count; i++) {
        BqlAggregate *r = &bql_aggregates[i];
        fprintf(stderr, "BQLSITE kind=%c core=%d count=%" PRIu64
                " sum_ns=%" PRId64 " max_ns=%" PRId64 " site=%s:%d\n",
                r->kind, r->core, r->count, r->wait_sum, r->wait_max,
                r->file ? r->file : "unknown", r->line);
    }
    fprintf(stderr, "BQLSPIN successes=%" PRIu64 " failures=%" PRIu64
            " count=%u\n", bql_spin_successes, bql_spin_failures,
            bql_spin_count);
    for (unsigned i = 0; i < count; i++) {
        BqlObservation *r = &bql_observations[i];
        fprintf(stderr, "BQLOWNER kind=%c core=%d start=%" PRId64
                " end=%" PRId64 " site=%s:%d\n", r->kind, r->core,
                r->begin, r->end, r->file ? r->file : "unknown", r->line);
    }
}

static void bql_observe_init(void)
{
    const char *minimum = getenv("TC4X_BQL_OWNER_MIN_NS");
    const char *spin = getenv("TC4X_BQL_SPIN");
    const char *spin_cpus = getenv("TC4X_BQL_SPIN_CPUS");
    const char *spin_stride = getenv("TC4X_BQL_SPIN_STRIDE");

    bql_observation_enabled = getenv("TC4X_BQL_OWNER_TRACE") != NULL;
    if (spin) {
        char *end;
        unsigned long value = strtoul(spin, &end, 0);
        if (!*end && value <= 1000000) {
            bql_spin_count = value;
        }
    }
    if (spin_cpus) {
        char *end;
        unsigned long value = strtoul(spin_cpus, &end, 0);
        if (!*end && value <= 0xff) {
            bql_spin_cpu_mask = value;
        }
    }
    if (spin_stride) {
        char *end;
        unsigned long value = strtoul(spin_stride, &end, 0);
        if (!*end && value >= 1 && value <= 64) {
            bql_spin_stride = value;
        }
    }
    if (bql_observation_enabled) {
        if (minimum) {
            char *end;
            long long value = strtoll(minimum, &end, 0);
            if (!*end && value >= 0) {
                bql_observation_min_ns = value;
            }
        }
        bql_observation_origin = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        atexit(bql_observe_dump);
    }
}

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
        e->cpu = trace_thread_cpu_ns();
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

void bql_lock_impl(const char *file, int line)
{
    QemuMutexLockFunc bql_lock_fn = qatomic_read(&bql_mutex_lock_func);

    g_assert(!bql_locked());
    if (bql_observation_enabled) {
        bql_wait_file = file;
        bql_wait_line = line;
        bql_wait_begin = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    }
    tc4x_irq_window_event(3, line);
    if (bql_spin_count && current_cpu && current_cpu->cpu_index < 32 &&
        (bql_spin_cpu_mask & (1u << current_cpu->cpu_index))) {
        unsigned delay = 0;
        for (unsigned i = 0; i < bql_spin_count; i++) {
            if (!delay) {
                if (!qemu_mutex_trylock_impl(&bql, file, line)) {
                    qatomic_inc(&bql_spin_successes);
                    tc4x_irq_window_event(4, line);
                    return;
                }
                delay = bql_spin_stride - 1;
            } else {
                /* A stride of one must retry, rather than wrap to UINT_MAX. */
                delay--;
            }
            cpu_relax();
        }
        qatomic_inc(&bql_spin_failures);
    }
    bql_lock_fn(&bql, file, line);
    tc4x_irq_window_event(4, line);
}

bool bql_trylock_impl(const char *file, int line)
{
    g_assert(!bql_locked());
    /* The ordinary mutex implementation maintains BQL ownership/debug state
     * on success, and makes no ownership change on EBUSY. */
    return qemu_mutex_trylock_impl(&bql, file, line) == 0;
}

void bql_unlock(void)
{
    g_assert(bql_locked());
    g_assert(!bql_unlock_blocked);
    qemu_mutex_unlock(&bql);
}

void qemu_cond_wait_bql(QemuCond *cond)
{
    qemu_cond_wait(cond, &bql);
}

void qemu_cond_timedwait_bql(QemuCond *cond, int ms)
{
    if (bql_observation_enabled) { bql_observe_release(); }
    qemu_cond_timedwait(cond, &bql, ms);
    if (bql_observation_enabled) {
        bql_observe_acquired(0, "condition-reacquire", 0);
    }
}

/* signal CPU creation */
void cpu_thread_signal_created(CPUState *cpu)
{
    cpu->created = true;
    qemu_cond_signal(&qemu_cpu_cond);
}

/* signal CPU destruction */
void cpu_thread_signal_destroyed(CPUState *cpu)
{
    cpu->created = false;
    qemu_cond_signal(&qemu_cpu_cond);
}

void cpu_pause(CPUState *cpu)
{
    if (qemu_cpu_is_self(cpu)) {
        qemu_cpu_stop(cpu, true);
    } else {
        cpu->stop = true;
        cpu_exit(cpu);
    }
}

void cpu_resume(CPUState *cpu)
{
    cpu->exception_index = -1;
    cpu->stop = false;
    cpu->stopped = false;
    qemu_cpu_kick(cpu);
}

static bool all_vcpus_paused(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        if (!cpu->stopped) {
            return false;
        }
    }

    return true;
}

void pause_all_vcpus(void)
{
    CPUState *cpu;

    qemu_clock_enable(QEMU_CLOCK_VIRTUAL, false);
    CPU_FOREACH(cpu) {
        cpu_pause(cpu);
    }

    /* We need to drop the replay_lock so any vCPU threads woken up
     * can finish their replay tasks
     */
    replay_mutex_unlock();

    while (!all_vcpus_paused()) {
        qemu_cond_wait(&qemu_pause_cond, &bql);
        /* FIXME: is this needed? */
        CPU_FOREACH(cpu) {
            qemu_cpu_kick(cpu);
        }
    }

    bql_unlock();
    replay_mutex_lock();
    bql_lock();
}

void resume_all_vcpus(void)
{
    CPUState *cpu;

    if (!runstate_is_running()) {
        return;
    }

    qemu_clock_enable(QEMU_CLOCK_VIRTUAL, true);
    CPU_FOREACH(cpu) {
        cpu_resume(cpu);
    }
}

void cpu_remove_sync(CPUState *cpu)
{
    cpu->stop = true;
    cpu->unplug = true;
    cpu_exit(cpu);
    bql_unlock();
    qemu_thread_join(cpu->thread);
    bql_lock();
}

void cpus_register_accel(const AccelOpsClass *ops)
{
    assert(ops != NULL);
    assert(ops->create_vcpu_thread != NULL); /* mandatory */
    assert(ops->handle_interrupt);

    cpus_accel = ops;
}

const AccelOpsClass *cpus_get_accel(void)
{
    /* broken if we call this early */
    assert(cpus_accel);
    return cpus_accel;
}

void qemu_init_vcpu(CPUState *cpu)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    cpu->nr_threads =  ms->smp.threads;
    cpu->stopped = true;
    cpu->random_seed = qemu_guest_random_seed_thread_part1();

    if (!cpu->as) {
        /* If the target cpu hasn't set up any address spaces itself,
         * give it the default one.
         */
        cpu_address_space_init(cpu, 0, "cpu-memory", cpu->memory);
    }

    /* accelerators all implement the AccelOpsClass */
    g_assert(cpus_accel != NULL && cpus_accel->create_vcpu_thread != NULL);
    cpus_accel->create_vcpu_thread(cpu);

    while (!cpu->created) {
        qemu_cond_wait(&qemu_cpu_cond, &bql);
    }
}

void cpu_stop_current(void)
{
    if (current_cpu) {
        current_cpu->stop = true;
        cpu_exit(current_cpu);
    }
}
