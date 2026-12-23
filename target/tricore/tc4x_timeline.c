/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "system/tc4x_timeline.h"
#include "system/memory.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "exec/helper-proto.h"

#define TC4X_TIMELINE_MAX_PAIRS 16
#define TC4X_TIMELINE_DEFAULT_CAPACITY 65536
#define TC4X_TIMELINE_MAX_CAPACITY (1U << 22)
#define TC4X_MMIO_RECORD_CAPACITY 16384
#define TC4X_MMIO_MAX_CPUS 8
#define TC4X_SFR_TRACK_DEFAULT_LIMIT 4096

typedef struct TC4xTimelinePair {
    char name[32];
    uint32_t start;
    uint32_t end;
} TC4xTimelinePair;

typedef struct TC4xTimelineRecord {
    uint64_t seq;
    int64_t host_ns;
    int64_t host_raw_ns;
    int64_t thread_cpu_ns;
    int64_t virtual_ns;
    uint64_t a0;
    uint64_t a1;
    uint64_t a2;
    uint64_t a3;
    uint32_t pc;
    int32_t cpu;
    uint16_t kind;
    uint32_t id;
    int thread_id;
} TC4xTimelineRecord;

typedef struct TC4xMmioPending {
    bool active;
    bool waiting_resume;
    bool write;
    unsigned size;
    uint32_t pc;
    uint64_t addr;
    uint64_t value;
    uint64_t record_index;
    uint64_t retries;
    int64_t retry_ns;
    int64_t retry_cpu_ns;
    int64_t host_begin;
    int64_t host_raw_begin;
    int64_t cpu_begin;
    int thread_id_begin;
    int64_t virtual_begin;
    int64_t prepare_start;
    int64_t prepare_done;
    int64_t resolve_done;
    int64_t lock_start;
    int64_t lock_done;
    int64_t callback_start;
    int64_t callback_done;
    int64_t prepare_start_cpu;
    int64_t prepare_done_cpu;
    int64_t resolve_done_cpu;
    int64_t lock_start_cpu;
    int64_t lock_done_cpu;
    int64_t callback_start_cpu;
    int64_t callback_done_cpu;
    int64_t last_cpu_mark;
    int64_t host_end;
    int64_t host_raw_end;
    int64_t cpu_end;
    int thread_id_end;
    int64_t virtual_end;
    uint64_t resume_tb_count;
    uint64_t resume_translation_count;
    int64_t resume_translation_ns;
    int64_t resume_translation_cpu_ns;
    int64_t resume_translation_start;
    int64_t resume_translation_start_cpu;
    uint64_t resume_guest_insns;
    uint64_t resume_irq_requests;
    uint64_t resume_irq_accepts;
    uint64_t resume_irq_enter;
    uint64_t resume_irq_return;
    uint64_t resume_trap_enter;
    uint64_t resume_trap_return;
    uint32_t resume_first_pc;
    uint32_t resume_last_pc;
    uint64_t mr_offset;
    char mr_name[64];
} TC4xMmioPending;

typedef struct TC4xMmioRecord {
    uint64_t seq;
    int64_t host_begin;
    int64_t host_end;
    int64_t host_raw_begin;
    int64_t host_raw_end;
    int64_t cpu_begin;
    int64_t cpu_end;
    int64_t virtual_begin;
    int64_t virtual_end;
    int64_t lookup_ns;
    int64_t lookup_cpu_ns;
    int64_t prepare_ns;
    int64_t prepare_cpu_ns;
    int64_t resolve_ns;
    int64_t resolve_cpu_ns;
    int64_t lock_wait_ns;
    int64_t lock_wait_cpu_ns;
    int64_t callback_ns;
    int64_t callback_cpu_ns;
    int64_t tail_ns;
    int64_t tail_cpu_ns;
    int64_t resume_ns;
    int64_t resume_raw_ns;
    int64_t resume_cpu_ns;
    int resume_thread_id;
    int64_t retry_ns;
    int64_t retry_cpu_ns;
    uint64_t resume_tb_count;
    uint64_t resume_translation_count;
    int64_t resume_translation_ns;
    int64_t resume_translation_cpu_ns;
    uint64_t resume_guest_insns;
    uint64_t resume_irq_requests;
    uint64_t resume_irq_accepts;
    uint64_t resume_irq_enter;
    uint64_t resume_irq_return;
    uint64_t resume_trap_enter;
    uint64_t resume_trap_return;
    uint64_t addr;
    uint64_t value;
    uint64_t mr_offset;
    uint64_t retries;
    uint32_t pc;
    uint32_t size;
    uint32_t resume_first_pc;
    uint32_t resume_last_pc;
    bool write;
    int thread_id_begin;
    int thread_id_end;
    char mr_name[64];
} TC4xMmioRecord;

typedef struct TC4xSfrFirst {
    uint64_t seq;
    int64_t host_ns;
    int64_t virtual_ns;
    uint64_t addr;
    uint64_t value;
    uint64_t mr_offset;
    uint32_t pc;
    uint32_t size;
    int cpu;
    bool write;
    char mr_name[64];
} TC4xSfrFirst;

bool tc4x_timeline_is_enabled;
bool tc4x_timeline_pc_sample_is_enabled;
bool tc4x_timeline_mmio_probe_is_enabled;
static bool timeline_boundary_only;
static bool mmio_probe_enabled;
static bool mmio_track_all;
bool tc4x_timeline_mmio_context_enabled;
static char *timeline_path;
static TC4xTimelineRecord *records;
static uint64_t record_capacity;
static uint64_t record_count;
static int timeline_cpu = -1;
static int64_t timeline_start_ns = INT64_MIN;
static int64_t timeline_end_ns = INT64_MAX;
static uint64_t skipped_before_window;
static uint64_t skipped_after_window;
static uint32_t timeline_dump_started;
static uint32_t timeline_armed;
bool tc4x_timeline_irq_accept_is_enabled;
static bool timeline_thread_clock;
static uint64_t pc_lookup_hits;
static uint64_t pc_helper_calls;
static TC4xTimelinePair pairs[TC4X_TIMELINE_MAX_PAIRS];
static unsigned pair_count;
static char timeline_arm_pair[32];
static char timeline_flush_pair[32];
static TC4xMmioRecord *mmio_records;
static uint64_t mmio_record_count;
static TC4xMmioPending mmio_pending[TC4X_MMIO_MAX_CPUS];
static uint32_t mmio_current_pc[TC4X_MMIO_MAX_CPUS];
static uint32_t timeline_watch_addrs[3];
static uint32_t timeline_pc_task_addr;
static int64_t pc_sample_interval_ns;
static int64_t pc_sample_last_ns[TC4X_MMIO_MAX_CPUS];
static uint64_t pc_sample_interval_tbs;
static uint64_t pc_sample_tb_count[TC4X_MMIO_MAX_CPUS];
static bool sfr_track_enabled;
static uint64_t sfr_track_limit = TC4X_SFR_TRACK_DEFAULT_LIMIT;
static uint64_t sfr_track_overflow;
static GHashTable *sfr_first;

static const char *const kind_names[] = {
    [TC4X_TL_GUEST_ENTER] = "guest_enter",
    [TC4X_TL_GUEST_RETURN] = "guest_return",
    [TC4X_TL_STM_CMP_WRITE] = "stm_cmp_write",
    [TC4X_TL_STM_DUE] = "stm_due",
    [TC4X_TL_STM_TICK] = "stm_tick",
    [TC4X_TL_IRQ_REQUEST] = "irq_request",
    [TC4X_TL_IRQ_ACCEPT] = "irq_accept",
    [TC4X_TL_IRQ_CPU_ENTER] = "irq_cpu_enter",
    [TC4X_TL_IRQ_CLEAR] = "irq_clear",
    [TC4X_TL_IRQ_EXIT] = "irq_exit",
    [TC4X_TL_EXCEPTION_ENTER] = "exception_enter",
    [TC4X_TL_EXCEPTION_RETURN] = "exception_return",
    [TC4X_TL_I2C_BUSSTAT] = "i2c_busstat",
    [TC4X_TL_I2C_REG_WRITE] = "i2c_reg_write",
    [TC4X_TL_I2C_TICK] = "i2c_tick",
    [TC4X_TL_I2C_REQUEST] = "i2c_request",
    [TC4X_TL_I2C_COMPLETE] = "i2c_complete",
    [TC4X_TL_GETH_RESET] = "geth_reset",
    [TC4X_TL_PC_SAMPLE] = "pc_sample",
};

static void timeline_dump(void);

static gint compare_uint64(gconstpointer left, gconstpointer right)
{
    uint64_t a = *(const uint64_t *)left;
    uint64_t b = *(const uint64_t *)right;

    return (a > b) - (a < b);
}

static void sfr_track_dump(void)
{
    GArray *keys;
    GHashTableIter iter;
    gpointer key;

    if (!sfr_track_enabled || !sfr_first) {
        return;
    }
    fprintf(stderr, "SFRTRACK_BEGIN unique=%u overflow=%" PRIu64 "\n",
            g_hash_table_size(sfr_first), sfr_track_overflow);
    keys = g_array_sized_new(false, false, sizeof(uint64_t),
                             g_hash_table_size(sfr_first));
    g_hash_table_iter_init(&iter, sfr_first);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        g_array_append_val(keys, *(uint64_t *)key);
    }
    g_array_sort(keys, compare_uint64);
    for (unsigned i = 0; i < keys->len; i++) {
        uint64_t addr = g_array_index(keys, uint64_t, i);
        TC4xSfrFirst *row = g_hash_table_lookup(sfr_first, &addr);

        if (!row) {
            continue;
        }
        fprintf(stderr,
                "SFRTRACK seq=%" PRIu64 " host_ns=%" PRId64
                " virtual_ns=%" PRId64 " cpu=%d pc=%08x"
                " addr=%" PRIx64 " size=%u write=%u value=%" PRIx64
                " mr_offset=%" PRIx64 " mr=%s\n",
                row->seq, row->host_ns, row->virtual_ns, row->cpu,
                row->pc, row->addr, row->size, row->write, row->value,
                row->mr_offset, row->mr_name);
    }
    g_array_free(keys, true);
    fprintf(stderr, "SFRTRACK_END\n");
}

static void sfr_track_record(const TC4xMmioPending *pending,
                             int cpu_index, uint64_t seq)
{
    TC4xSfrFirst *row;
    uint64_t *key;

    if (!sfr_track_enabled) {
        return;
    }
    if (!sfr_first) {
        sfr_first = g_hash_table_new_full(
            g_int64_hash, g_int64_equal, g_free, g_free);
    }
    if (g_hash_table_contains(sfr_first, &pending->addr)) {
        return;
    }
    if (g_hash_table_size(sfr_first) >= sfr_track_limit) {
        sfr_track_overflow++;
        return;
    }
    key = g_new(uint64_t, 1);
    row = g_new0(TC4xSfrFirst, 1);
    *key = pending->addr;
    row->seq = seq;
    row->host_ns = pending->host_begin;
    row->virtual_ns = pending->virtual_begin;
    row->addr = pending->addr;
    row->value = pending->value;
    row->mr_offset = pending->mr_offset;
    row->pc = pending->pc;
    row->size = pending->size;
    row->cpu = cpu_index;
    row->write = pending->write;
    g_strlcpy(row->mr_name, pending->mr_name, sizeof(row->mr_name));
    g_hash_table_insert(sfr_first, key, row);
}

static uint32_t normalize_pc(uint32_t pc)
{
    /* CPU data/flash aliases differ only in address bit 29. */
    return pc & ~0x20000000U;
}

static void __attribute__((constructor)) tc4x_timeline_init(void)
{
    const char *capacity = getenv("TC4X_TIMELINE_CAPACITY");
    const char *pair_setting = getenv("TC4X_TIMELINE_PAIRS");
    const char *cpu = getenv("TC4X_TIMELINE_CPU");
    const char *start = getenv("TC4X_TIMELINE_START_NS");
    const char *end = getenv("TC4X_TIMELINE_END_NS");
    const char *arm_pair = getenv("TC4X_TIMELINE_ARM_PAIR");
    const char *flush_pair = getenv("TC4X_TIMELINE_FLUSH_PAIR");
    const char *watch_addrs = getenv("TC4X_TIMELINE_WATCH_ADDRS");
    const char *pc_sample_interval =
        getenv("TC4X_TIMELINE_PC_SAMPLE_NS");
    const char *pc_sample_tbs =
        getenv("TC4X_TIMELINE_PC_SAMPLE_TB");
    const char *pc_task_addr =
        getenv("TC4X_TIMELINE_PC_TASK_ADDR");
    const char *sfr_limit = getenv("TC4X_SFR_TRACK_LIMIT");

    timeline_path = getenv("TC4X_TIMELINE_FILE");
    if (!timeline_path || !timeline_path[0]) {
        return;
    }
    timeline_path = g_strdup(timeline_path);
    if (cpu) {
        timeline_cpu = g_ascii_strtoll(cpu, NULL, 0);
    }
    if (start && start[0]) {
        timeline_start_ns = g_ascii_strtoll(start, NULL, 0);
    }
    if (end && end[0]) {
        timeline_end_ns = g_ascii_strtoll(end, NULL, 0);
    }
    if (arm_pair) {
        g_strlcpy(timeline_arm_pair, arm_pair, sizeof(timeline_arm_pair));
    }
    if (flush_pair) {
        g_strlcpy(timeline_flush_pair, flush_pair,
                  sizeof(timeline_flush_pair));
    }
    if (watch_addrs) {
        g_auto(GStrv) values = g_strsplit(watch_addrs, ",", 3);

        for (unsigned i = 0; i < ARRAY_SIZE(timeline_watch_addrs) &&
                             values[i]; i++) {
            timeline_watch_addrs[i] =
                g_ascii_strtoull(values[i], NULL, 0);
        }
    }
    if (pc_sample_interval && pc_sample_interval[0]) {
        int64_t requested =
            g_ascii_strtoll(pc_sample_interval, NULL, 0);

        if (requested >= 100000 && requested <= 10000000000LL) {
            pc_sample_interval_ns = requested;
        }
    }
    if (pc_sample_tbs && pc_sample_tbs[0]) {
        uint64_t requested =
            g_ascii_strtoull(pc_sample_tbs, NULL, 0);

        if (requested >= 1 && requested <= 1000000) {
            pc_sample_interval_tbs = requested;
        }
    }
    if (pc_task_addr && pc_task_addr[0]) {
        timeline_pc_task_addr =
            g_ascii_strtoull(pc_task_addr, NULL, 0);
    }
    tc4x_timeline_irq_accept_is_enabled =
        getenv("TC4X_TIMELINE_IRQ_ACCEPT") != NULL;
    timeline_thread_clock =
        getenv("TC4X_TIMELINE_THREAD_CLOCK") != NULL;
    timeline_boundary_only =
        getenv("TC4X_TIMELINE_BOUNDARY_ONLY") != NULL;
    mmio_probe_enabled =
        getenv("TC4X_TIMELINE_MMIO_PROBE") != NULL;
    mmio_track_all = getenv("TC4X_MMIO_TRACK_ALL") != NULL;
    sfr_track_enabled = getenv("TC4X_SFR_TRACK") != NULL;
    if (sfr_limit && sfr_limit[0]) {
        uint64_t requested = g_ascii_strtoull(sfr_limit, NULL, 0);

        if (requested) {
            sfr_track_limit =
                MIN(requested, TC4X_MMIO_RECORD_CAPACITY);
        }
    }
    tc4x_timeline_mmio_probe_is_enabled = mmio_probe_enabled;
    tc4x_timeline_mmio_context_enabled =
        mmio_probe_enabled &&
        getenv("TC4X_MMIO_CONTEXT_STATS") != NULL;
    record_capacity = capacity ?
        g_ascii_strtoull(capacity, NULL, 0) :
        TC4X_TIMELINE_DEFAULT_CAPACITY;
    record_capacity = MIN(MAX(record_capacity, 1024),
                          TC4X_TIMELINE_MAX_CAPACITY);
    records = g_new0(TC4xTimelineRecord, record_capacity);
    if (mmio_probe_enabled) {
        mmio_records = g_new0(TC4xMmioRecord, TC4X_MMIO_RECORD_CAPACITY);
    }

    if (pair_setting) {
        g_auto(GStrv) groups = g_strsplit(pair_setting, ";", -1);

        for (unsigned i = 0; groups[i] && pair_count < ARRAY_SIZE(pairs); i++) {
            g_auto(GStrv) parts = g_strsplit(groups[i], "=", 2);
            g_auto(GStrv) bounds = parts[1] ? g_strsplit(parts[1], ",", 2) : NULL;

            if (!parts[0] || !parts[1] || !bounds || !bounds[0] ||
                !bounds[1] || !parts[0][0]) {
                continue;
            }
            g_strlcpy(pairs[pair_count].name, parts[0],
                      sizeof(pairs[pair_count].name));
            pairs[pair_count].start =
                g_ascii_strtoull(bounds[0], NULL, 0);
            pairs[pair_count].end =
                g_ascii_strtoull(bounds[1], NULL, 0);
            pair_count++;
        }
    }
    tc4x_timeline_pc_sample_is_enabled =
        pc_sample_interval_ns > 0 || pc_sample_interval_tbs > 0;
    tc4x_timeline_is_enabled = true;
}

void tc4x_timeline_sample_cpu(CPUState *cpu, uint32_t pc)
{
    int64_t now;
    int64_t elapsed;
    int index;
    struct timespec raw;
    struct timespec thread;
    uint32_t task_id = UINT32_MAX;

    if (!tc4x_timeline_pc_sample_enabled() || !cpu ||
        cpu->cpu_index < 0 || cpu->cpu_index >= TC4X_MMIO_MAX_CPUS ||
        (timeline_cpu >= 0 && cpu->cpu_index != timeline_cpu) ||
        qatomic_read(&timeline_dump_started)) {
        return;
    }
    index = cpu->cpu_index;
    if (pc_sample_interval_tbs) {
        if (++pc_sample_tb_count[index] < pc_sample_interval_tbs) {
            return;
        }
        pc_sample_tb_count[index] = 0;
        elapsed = pc_sample_interval_tbs;
    } else {
        now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        if (pc_sample_last_ns[index] &&
            now - pc_sample_last_ns[index] < pc_sample_interval_ns) {
            return;
        }
        elapsed = pc_sample_last_ns[index] ?
            now - pc_sample_last_ns[index] : 0;
        pc_sample_last_ns[index] = now;
    }
    clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &thread);
    if (timeline_pc_task_addr) {
        task_id = tc4x_target_read_u32(cpu, timeline_pc_task_addr);
    }
    tc4x_timeline_record(TC4X_TL_PC_SAMPLE, 0, index, pc,
                         elapsed, task_id,
                         (int64_t)raw.tv_sec * 1000000000LL + raw.tv_nsec,
                         (int64_t)thread.tv_sec * 1000000000LL +
                         thread.tv_nsec);
}

void tc4x_timeline_record(unsigned kind, unsigned id, int cpu, uint32_t pc,
                          uint64_t a0, uint64_t a1, uint64_t a2,
                          uint64_t a3)
{
    uint64_t seq;
    uint64_t slot;
    TC4xTimelineRecord *record;
    struct timespec host;
    struct timespec raw;
    struct timespec thread;
    int64_t virtual_ns;

    if (!tc4x_timeline_is_enabled ||
        qatomic_read(&timeline_dump_started) ||
        (timeline_boundary_only &&
         kind != TC4X_TL_GUEST_ENTER && kind != TC4X_TL_GUEST_RETURN &&
         kind != TC4X_TL_PC_SAMPLE) ||
        (timeline_cpu >= 0 && cpu >= 0 && cpu != timeline_cpu)) {
        return;
    }
    virtual_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (virtual_ns < timeline_start_ns) {
        qatomic_inc(&skipped_before_window);
        return;
    }
    if (virtual_ns > timeline_end_ns) {
        qatomic_inc(&skipped_after_window);
        timeline_dump();
        return;
    }
    seq = qatomic_fetch_inc(&record_count);
    if (seq >= record_capacity) {
        return;
    }
    slot = seq % record_capacity;
    clock_gettime(CLOCK_MONOTONIC, &host);
    record = &records[slot];
    record->seq = seq;
    record->host_ns = (int64_t)host.tv_sec * 1000000000LL + host.tv_nsec;
    if (timeline_thread_clock) {
        clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &thread);
        record->host_raw_ns =
            (int64_t)raw.tv_sec * 1000000000LL + raw.tv_nsec;
        record->thread_cpu_ns =
            (int64_t)thread.tv_sec * 1000000000LL + thread.tv_nsec;
        record->thread_id = qemu_get_thread_id();
    } else {
        record->host_raw_ns = 0;
        record->thread_cpu_ns = 0;
        record->thread_id = -1;
    }
    record->virtual_ns = virtual_ns;
    record->a0 = a0;
    record->a1 = a1;
    record->a2 = a2;
    record->a3 = a3;
    record->pc = pc;
    record->cpu = cpu;
    record->kind = kind;
    record->id = id;
}

uint32_t tc4x_timeline_pc_event(uint32_t pc)
{
    uint32_t normalized;

    if (!tc4x_timeline_is_enabled) {
        return 0;
    }
    normalized = normalize_pc(pc);
    for (unsigned i = 0; i < pair_count; i++) {
        if (normalized == normalize_pc(pairs[i].start)) {
            qatomic_inc(&pc_lookup_hits);
            return ((i << 1) | 1) + 1;
        }
    }
    return 0;
}

void tc4x_timeline_record_pc_event(uint32_t event, int cpu, uint32_t pc,
                                   uint32_t a0, uint32_t a1,
                                   uint32_t a2, uint32_t a3)
{
    unsigned pair;
    bool enter;

    if (!event || !tc4x_timeline_is_enabled) {
        return;
    }
    qatomic_inc(&pc_helper_calls);
    event--;
    pair = event >> 1;
    enter = event & 1;
    if (pair >= pair_count) {
        return;
    }
    tc4x_timeline_record(
        enter ? TC4X_TL_GUEST_ENTER : TC4X_TL_GUEST_RETURN,
        pair, cpu, pc, a0, a1, a2, a3);
    if (enter && timeline_arm_pair[0] &&
        !strcmp(pairs[pair].name, timeline_arm_pair)) {
        qatomic_set(&timeline_armed, 1);
    }
}

bool tc4x_timeline_ret_pc(uint32_t pc)
{
    uint32_t normalized;

    if (!tc4x_timeline_is_enabled) {
        return false;
    }
    normalized = normalize_pc(pc);
    for (unsigned i = 0; i < pair_count; i++) {
        uint32_t start = normalize_pc(pairs[i].start);
        uint32_t end = normalize_pc(pairs[i].end);

        if (normalized >= start && normalized < end) {
            return true;
        }
    }
    return false;
}

static bool mmio_pc_in_range(uint32_t pc)
{
    uint32_t normalized = normalize_pc(pc);

    if (mmio_track_all) {
        return true;
    }
    for (unsigned i = 0; i < pair_count; i++) {
        uint32_t start;
        uint32_t end;

        if (strcmp(pairs[i].name, "gethpms") &&
            strcmp(pairs[i].name, "gethaccen")) {
            continue;
        }
        start = normalize_pc(pairs[i].start);
        end = normalize_pc(pairs[i].end);
        if (normalized >= start && normalized < end) {
            return true;
        }
    }
    return false;
}

bool tc4x_timeline_mmio_insn(uint32_t pc)
{
    return tc4x_timeline_is_enabled && mmio_probe_enabled && mmio_pc_in_range(pc);
}

static inline int64_t host_monotonic_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
}

static inline int64_t host_monotonic_raw_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    return (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
}

static inline int64_t thread_cpu_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
}

void tc4x_timeline_mmio_set_pc(CPUState *cpu, uint32_t pc)
{
    unsigned index;
    TC4xMmioPending *pending;

    if (!tc4x_timeline_mmio_insn(pc) || !cpu || cpu->cpu_index < 0 ||
        (timeline_cpu >= 0 && cpu->cpu_index != timeline_cpu) ||
        cpu->cpu_index >= TC4X_MMIO_MAX_CPUS) {
        return;
    }
    index = cpu->cpu_index;
    mmio_current_pc[index] = pc;
    pending = &mmio_pending[index];
    if (pending->waiting_resume &&
        pending->record_index < mmio_record_count) {
        TC4xMmioRecord *record = &mmio_records[pending->record_index];

        record->resume_ns = host_monotonic_ns() - pending->host_end;
        record->resume_raw_ns =
            host_monotonic_raw_ns() - record->host_raw_end;
        record->resume_cpu_ns = thread_cpu_ns() - record->cpu_end;
        record->resume_thread_id = qemu_get_thread_id();
        record->resume_tb_count = pending->resume_tb_count;
        record->resume_translation_count = pending->resume_translation_count;
        record->resume_translation_ns = pending->resume_translation_ns;
        record->resume_translation_cpu_ns =
            pending->resume_translation_cpu_ns;
        record->resume_guest_insns = pending->resume_guest_insns;
        record->resume_irq_requests = pending->resume_irq_requests;
        record->resume_irq_accepts = pending->resume_irq_accepts;
        record->resume_irq_enter = pending->resume_irq_enter;
        record->resume_irq_return = pending->resume_irq_return;
        record->resume_trap_enter = pending->resume_trap_enter;
        record->resume_trap_return = pending->resume_trap_return;
        record->resume_first_pc = pending->resume_first_pc;
        record->resume_last_pc = pending->resume_last_pc;
        pending->waiting_resume = false;
    }
}

static TC4xMmioPending *mmio_context_pending(int cpu)
{
    TC4xMmioPending *pending;

    if (!tc4x_timeline_mmio_context_enabled || cpu < 0 ||
        cpu >= TC4X_MMIO_MAX_CPUS ||
        (timeline_cpu >= 0 && cpu != timeline_cpu)) {
        return NULL;
    }
    pending = &mmio_pending[cpu];
    return pending->waiting_resume ? pending : NULL;
}

void tc4x_timeline_mmio_note_tb(CPUState *cpu, uint32_t pc,
                                uint32_t insns, bool translated)
{
    TC4xMmioPending *pending;

    if (!cpu) {
        return;
    }
    pending = mmio_context_pending(cpu->cpu_index);
    if (!pending) {
        return;
    }
    if (!pending->resume_tb_count) {
        pending->resume_first_pc = pc;
    }
    pending->resume_last_pc = pc;
    pending->resume_tb_count++;
    pending->resume_guest_insns += insns;
    pending->resume_translation_count += translated;
}

void tc4x_timeline_mmio_translation_start(CPUState *cpu)
{
    TC4xMmioPending *pending;

    if (!cpu) {
        return;
    }
    pending = mmio_context_pending(cpu->cpu_index);
    if (!pending) {
        return;
    }
    pending->resume_translation_start = host_monotonic_ns();
    pending->resume_translation_start_cpu = thread_cpu_ns();
}

void tc4x_timeline_mmio_translation_done(CPUState *cpu)
{
    TC4xMmioPending *pending;

    if (!cpu) {
        return;
    }
    pending = mmio_context_pending(cpu->cpu_index);
    if (!pending || !pending->resume_translation_start) {
        return;
    }
    pending->resume_translation_ns +=
        host_monotonic_ns() - pending->resume_translation_start;
    pending->resume_translation_cpu_ns +=
        thread_cpu_ns() - pending->resume_translation_start_cpu;
    pending->resume_translation_start = 0;
    pending->resume_translation_start_cpu = 0;
}

void tc4x_timeline_mmio_note_irq(int cpu, bool accepted)
{
    TC4xMmioPending *pending = mmio_context_pending(cpu);

    if (!pending) {
        return;
    }
    if (accepted) {
        pending->resume_irq_accepts++;
    } else {
        pending->resume_irq_requests++;
    }
}

void tc4x_timeline_mmio_note_exception(CPUState *cpu, bool enter, bool irq)
{
    TC4xMmioPending *pending;

    if (!cpu) {
        return;
    }
    pending = mmio_context_pending(cpu->cpu_index);
    if (!pending) {
        return;
    }
    if (enter && irq) {
        pending->resume_irq_enter++;
    } else if (!enter && irq) {
        pending->resume_irq_return++;
    } else if (enter) {
        pending->resume_trap_enter++;
    } else {
        pending->resume_trap_return++;
    }
}

bool tc4x_timeline_mmio_active(CPUState *cpu)
{
    return mmio_probe_enabled && cpu && cpu->cpu_index >= 0 &&
           (timeline_cpu < 0 || cpu->cpu_index == timeline_cpu) &&
           cpu->cpu_index < TC4X_MMIO_MAX_CPUS &&
           mmio_pending[cpu->cpu_index].active;
}

bool tc4x_timeline_mmio_begin(CPUState *cpu, uint64_t addr, uint64_t value,
                              unsigned size, bool is_write)
{
    TC4xMmioPending *pending;
    uint32_t pc;
    int64_t now;

    if (!mmio_probe_enabled || !cpu || cpu->cpu_index < 0 ||
        (timeline_cpu >= 0 && cpu->cpu_index != timeline_cpu) ||
        cpu->cpu_index >= TC4X_MMIO_MAX_CPUS) {
        return false;
    }
    pc = mmio_current_pc[cpu->cpu_index];
    if (!mmio_pc_in_range(pc)) {
        return false;
    }
    pending = &mmio_pending[cpu->cpu_index];
    now = host_monotonic_ns();
    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < timeline_start_ns ||
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= timeline_end_ns) {
        return false;
    }
    if (pending->active && pending->pc == pc && pending->addr == addr &&
        pending->size == size && pending->write == is_write) {
        int64_t cpu_now = thread_cpu_ns();

        pending->retries++;
        pending->retry_ns += now - pending->host_begin;
        pending->retry_cpu_ns += cpu_now - pending->last_cpu_mark;
        pending->last_cpu_mark = cpu_now;
    } else {
        memset(pending, 0, sizeof(*pending));
        pending->pc = pc;
        pending->addr = addr;
        pending->size = size;
        pending->write = is_write;
    }
    pending->active = true;
    pending->waiting_resume = false;
    pending->value = value;
    pending->host_begin = now;
    pending->host_raw_begin = host_monotonic_raw_ns();
    pending->cpu_begin = thread_cpu_ns();
    pending->thread_id_begin = qemu_get_thread_id();
    pending->last_cpu_mark = pending->cpu_begin;
    pending->virtual_begin = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    pending->prepare_start = 0;
    pending->prepare_done = 0;
    pending->resolve_done = 0;
    pending->lock_start = 0;
    pending->lock_done = 0;
    pending->callback_start = 0;
    pending->callback_done = 0;
    pending->prepare_start_cpu = 0;
    pending->prepare_done_cpu = 0;
    pending->resolve_done_cpu = 0;
    pending->lock_start_cpu = 0;
    pending->lock_done_cpu = 0;
    pending->callback_start_cpu = 0;
    pending->callback_done_cpu = 0;
    pending->mr_offset = 0;
    pending->mr_name[0] = '\0';
    return true;
}

void tc4x_timeline_mmio_prepare_start(CPUState *cpu)
{
    if (tc4x_timeline_mmio_active(cpu)) {
        mmio_pending[cpu->cpu_index].prepare_start = host_monotonic_ns();
        mmio_pending[cpu->cpu_index].prepare_start_cpu = thread_cpu_ns();
    }
}

void tc4x_timeline_mmio_prepare_done(CPUState *cpu)
{
    if (tc4x_timeline_mmio_active(cpu)) {
        mmio_pending[cpu->cpu_index].prepare_done = host_monotonic_ns();
        mmio_pending[cpu->cpu_index].prepare_done_cpu = thread_cpu_ns();
    }
}

void tc4x_timeline_mmio_resolve_done(CPUState *cpu, const char *mr_name,
                                     uint64_t mr_offset)
{
    TC4xMmioPending *pending;

    if (!tc4x_timeline_mmio_active(cpu)) {
        return;
    }
    pending = &mmio_pending[cpu->cpu_index];
    pending->resolve_done = host_monotonic_ns();
    pending->resolve_done_cpu = thread_cpu_ns();
    pending->mr_offset = mr_offset;
    g_strlcpy(pending->mr_name, mr_name ? mr_name : "",
              sizeof(pending->mr_name));
}

void tc4x_timeline_mmio_lock_start(CPUState *cpu)
{
    if (tc4x_timeline_mmio_active(cpu)) {
        mmio_pending[cpu->cpu_index].lock_start = host_monotonic_ns();
        mmio_pending[cpu->cpu_index].lock_start_cpu = thread_cpu_ns();
    }
}

void tc4x_timeline_mmio_lock_done(CPUState *cpu)
{
    if (tc4x_timeline_mmio_active(cpu)) {
        mmio_pending[cpu->cpu_index].lock_done = host_monotonic_ns();
        mmio_pending[cpu->cpu_index].lock_done_cpu = thread_cpu_ns();
    }
}

void tc4x_timeline_mmio_callback_start(CPUState *cpu)
{
    if (tc4x_timeline_mmio_active(cpu)) {
        mmio_pending[cpu->cpu_index].callback_start = host_monotonic_ns();
        mmio_pending[cpu->cpu_index].callback_start_cpu = thread_cpu_ns();
    }
}

void tc4x_timeline_mmio_callback_done(CPUState *cpu)
{
    if (tc4x_timeline_mmio_active(cpu)) {
        mmio_pending[cpu->cpu_index].callback_done = host_monotonic_ns();
        mmio_pending[cpu->cpu_index].callback_done_cpu = thread_cpu_ns();
    }
}

void tc4x_timeline_mmio_end(CPUState *cpu)
{
    TC4xMmioPending *pending;
    TC4xMmioRecord *record;
    uint64_t seq;

    if (!tc4x_timeline_mmio_active(cpu)) {
        return;
    }
    pending = &mmio_pending[cpu->cpu_index];
    pending->host_end = host_monotonic_ns();
    pending->host_raw_end = host_monotonic_raw_ns();
    pending->cpu_end = thread_cpu_ns();
    pending->thread_id_end = qemu_get_thread_id();
    pending->virtual_end = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    seq = qatomic_fetch_inc(&mmio_record_count);
    sfr_track_record(pending, cpu->cpu_index, seq);
    pending->active = false;
    mmio_current_pc[cpu->cpu_index] = 0;
    if (seq >= TC4X_MMIO_RECORD_CAPACITY) {
        return;
    }
    record = &mmio_records[seq];
    record->seq = seq;
    record->host_begin = pending->host_begin;
    record->host_end = pending->host_end;
    record->host_raw_begin = pending->host_raw_begin;
    record->host_raw_end = pending->host_raw_end;
    record->cpu_begin = pending->cpu_begin;
    record->cpu_end = pending->cpu_end;
    record->thread_id_begin = pending->thread_id_begin;
    record->thread_id_end = pending->thread_id_end;
    record->virtual_begin = pending->virtual_begin;
    record->virtual_end = pending->virtual_end;
    record->lookup_ns = pending->prepare_start ?
        pending->prepare_start - pending->host_begin : 0;
    record->lookup_cpu_ns = pending->prepare_start_cpu ?
        pending->prepare_start_cpu - pending->cpu_begin : 0;
    record->prepare_ns = pending->prepare_start && pending->prepare_done ?
        pending->prepare_done - pending->prepare_start : 0;
    record->prepare_cpu_ns =
        pending->prepare_start_cpu && pending->prepare_done_cpu ?
        pending->prepare_done_cpu - pending->prepare_start_cpu : 0;
    record->resolve_ns = pending->prepare_done && pending->resolve_done ?
        pending->resolve_done - pending->prepare_done : 0;
    record->resolve_cpu_ns =
        pending->prepare_done_cpu && pending->resolve_done_cpu ?
        pending->resolve_done_cpu - pending->prepare_done_cpu : 0;
    record->lock_wait_ns = pending->lock_start && pending->lock_done ?
        pending->lock_done - pending->lock_start : 0;
    record->lock_wait_cpu_ns =
        pending->lock_start_cpu && pending->lock_done_cpu ?
        pending->lock_done_cpu - pending->lock_start_cpu : 0;
    record->callback_ns =
        pending->callback_start && pending->callback_done ?
        pending->callback_done - pending->callback_start : 0;
    record->callback_cpu_ns =
        pending->callback_start_cpu && pending->callback_done_cpu ?
        pending->callback_done_cpu - pending->callback_start_cpu : 0;
    record->tail_ns = pending->callback_done ?
        pending->host_end - pending->callback_done : 0;
    record->tail_cpu_ns = pending->callback_done_cpu ?
        pending->cpu_end - pending->callback_done_cpu : 0;
    record->resume_ns = -1;
    record->resume_raw_ns = -1;
    record->resume_cpu_ns = -1;
    record->resume_thread_id = -1;
    record->retry_ns = pending->retry_ns;
    record->retry_cpu_ns = pending->retry_cpu_ns;
    record->addr = pending->addr;
    record->value = pending->value;
    record->mr_offset = pending->mr_offset;
    record->retries = pending->retries;
    record->pc = pending->pc;
    record->size = pending->size;
    record->write = pending->write;
    g_strlcpy(record->mr_name, pending->mr_name, sizeof(record->mr_name));
    pending->record_index = seq;
    pending->resume_tb_count = 0;
    pending->resume_translation_count = 0;
    pending->resume_translation_ns = 0;
    pending->resume_translation_cpu_ns = 0;
    pending->resume_translation_start = 0;
    pending->resume_translation_start_cpu = 0;
    pending->resume_guest_insns = 0;
    pending->resume_irq_requests = 0;
    pending->resume_irq_accepts = 0;
    pending->resume_irq_enter = 0;
    pending->resume_irq_return = 0;
    pending->resume_trap_enter = 0;
    pending->resume_trap_return = 0;
    pending->resume_first_pc = 0;
    pending->resume_last_pc = 0;
    pending->waiting_resume = true;
}

void tc4x_timeline_mmio_cancel(CPUState *cpu)
{
    if (cpu && cpu->cpu_index >= 0 &&
        cpu->cpu_index < TC4X_MMIO_MAX_CPUS) {
        mmio_pending[cpu->cpu_index].active = false;
        mmio_current_pc[cpu->cpu_index] = 0;
    }
}

void tc4x_timeline_record_ret(int cpu, uint32_t pc, uint32_t result,
                              uint32_t watch0, uint32_t watch1,
                              uint32_t watch2)
{
    uint32_t normalized;
    bool flush;

    if (!tc4x_timeline_is_enabled ||
        (timeline_cpu >= 0 && cpu != timeline_cpu)) {
        return;
    }
    normalized = normalize_pc(pc);
    flush = false;
    for (unsigned i = 0; i < pair_count; i++) {
        uint32_t start = normalize_pc(pairs[i].start);
        uint32_t end = normalize_pc(pairs[i].end);

        if (normalized >= start && normalized < end) {
            tc4x_timeline_record(TC4X_TL_GUEST_RETURN, i, cpu, pc,
                                 result, watch0, watch1, watch2);
            if (timeline_flush_pair[0] &&
                !strcmp(pairs[i].name, timeline_flush_pair)) {
                flush = true;
            }
            if (!strcmp(pairs[i].name, "gethpms") ||
                !strcmp(pairs[i].name, "gethaccen")) {
                if (cpu >= 0 && cpu < TC4X_MMIO_MAX_CPUS) {
                    mmio_current_pc[cpu] = 0;
                }
            }
        }
    }
    if (flush && qatomic_read(&timeline_armed)) {
        timeline_dump();
    }
}

uint32_t tc4x_timeline_watch_addr(unsigned index)
{
    return index < ARRAY_SIZE(timeline_watch_addrs) ?
           timeline_watch_addrs[index] : 0;
}

static void timeline_dump(void)
{
    FILE *stream;
    uint64_t total;
    uint64_t first;

    if (!tc4x_timeline_is_enabled ||
        qatomic_cmpxchg(&timeline_dump_started, 0, 1) != 0) {
        return;
    }
    stream = fopen(timeline_path, "w");
    if (!stream) {
        error_report("tc4x-timeline: cannot open %s", timeline_path);
        qatomic_set(&timeline_dump_started, 0);
        return;
    }
    total = qatomic_read(&record_count);
    first = 0;
    uint64_t kept = MIN(total, record_capacity);
    fprintf(stream,
            "{\"event\":\"header\",\"capacity\":%" PRIu64
            ",\"total\":%" PRIu64 ",\"kept\":%" PRIu64
            ",\"dropped\":%" PRIu64 ",\"pairs\":%u,"
            "\"pc_lookup_hits\":%" PRIu64 ",\"pc_helper_calls\":%" PRIu64
            ",\"window_start_ns\":%" PRId64 ",\"window_end_ns\":%" PRId64
            ",\"skipped_before_window\":%" PRIu64
            ",\"skipped_after_window\":%" PRIu64
            ",\"boundary_only\":%u,\"mmio_probe\":%u"
            ",\"pc_task_addr\":%u"
            "}\n",
            record_capacity, total, kept, total - kept, pair_count,
            qatomic_read(&pc_lookup_hits), qatomic_read(&pc_helper_calls),
            timeline_start_ns, timeline_end_ns,
            qatomic_read(&skipped_before_window),
            qatomic_read(&skipped_after_window),
            timeline_boundary_only, mmio_probe_enabled,
            timeline_pc_task_addr);
    if (mmio_probe_enabled) {
        uint64_t mmio_total = qatomic_read(&mmio_record_count);
        uint64_t mmio_kept = MIN(mmio_total, TC4X_MMIO_RECORD_CAPACITY);

        fprintf(stream,
                "{\"event\":\"mmio_header\",\"capacity\":%u,"
                "\"total\":%" PRIu64 ",\"kept\":%" PRIu64
                ",\"dropped\":%" PRIu64 "}\n",
                TC4X_MMIO_RECORD_CAPACITY, mmio_total, mmio_kept,
                mmio_total - mmio_kept);
        for (uint64_t seq = 0; seq < mmio_kept; seq++) {
            TC4xMmioRecord *record = &mmio_records[seq];

            fprintf(stream,
                    "{\"event\":\"mmio_access\",\"seq\":%" PRIu64
                    ",\"host_begin_ns\":%" PRId64
                    ",\"host_end_ns\":%" PRId64
                    ",\"host_raw_begin_ns\":%" PRId64
                    ",\"host_raw_end_ns\":%" PRId64
                    ",\"cpu_begin_ns\":%" PRId64
                    ",\"cpu_end_ns\":%" PRId64
                    ",\"thread_id_begin\":%d"
                    ",\"thread_id_end\":%d"
                    ",\"virtual_begin_ns\":%" PRId64
                    ",\"virtual_end_ns\":%" PRId64
                    ",\"lookup_ns\":%" PRId64
                    ",\"lookup_cpu_ns\":%" PRId64
                    ",\"prepare_ns\":%" PRId64
                    ",\"prepare_cpu_ns\":%" PRId64
                    ",\"resolve_ns\":%" PRId64
                    ",\"resolve_cpu_ns\":%" PRId64
                    ",\"lock_wait_ns\":%" PRId64
                    ",\"lock_wait_cpu_ns\":%" PRId64
                    ",\"callback_ns\":%" PRId64
                    ",\"callback_cpu_ns\":%" PRId64
                    ",\"tail_ns\":%" PRId64
                    ",\"tail_cpu_ns\":%" PRId64
                    ",\"resume_ns\":%" PRId64
                    ",\"resume_raw_ns\":%" PRId64
                    ",\"resume_cpu_ns\":%" PRId64
                    ",\"resume_thread_id\":%d"
                    ",\"resume_tb_count\":%" PRIu64
                    ",\"resume_translation_count\":%" PRIu64
                    ",\"resume_translation_ns\":%" PRId64
                    ",\"resume_translation_cpu_ns\":%" PRId64
                    ",\"resume_guest_insns\":%" PRIu64
                    ",\"resume_irq_requests\":%" PRIu64
                    ",\"resume_irq_accepts\":%" PRIu64
                    ",\"resume_irq_enter\":%" PRIu64
                    ",\"resume_irq_return\":%" PRIu64
                    ",\"resume_trap_enter\":%" PRIu64
                    ",\"resume_trap_return\":%" PRIu64
                    ",\"resume_first_pc\":\"%08x\""
                    ",\"resume_last_pc\":\"%08x\""
                    ",\"retry_ns\":%" PRId64
                    ",\"retry_cpu_ns\":%" PRId64
                    ",\"retries\":%" PRIu64
                    ",\"pc\":\"%08x\",\"addr\":\"0x%08" PRIx64
                    "\",\"mr_offset\":\"0x%08" PRIx64
                    "\",\"size\":%u,\"write\":%u,\"value\":\"0x%08" PRIx64
                    "\",\"mr\":\"%s\"}\n",
                    record->seq, record->host_begin, record->host_end,
                    record->host_raw_begin, record->host_raw_end,
                    record->cpu_begin, record->cpu_end,
                    record->thread_id_begin, record->thread_id_end,
                    record->virtual_begin, record->virtual_end,
                    record->lookup_ns, record->lookup_cpu_ns,
                    record->prepare_ns, record->prepare_cpu_ns,
                    record->resolve_ns, record->resolve_cpu_ns,
                    record->lock_wait_ns, record->lock_wait_cpu_ns,
                    record->callback_ns, record->callback_cpu_ns,
                    record->tail_ns, record->tail_cpu_ns,
                    record->resume_ns, record->resume_raw_ns,
                    record->resume_cpu_ns, record->resume_thread_id,
                    record->resume_tb_count,
                    record->resume_translation_count,
                    record->resume_translation_ns,
                    record->resume_translation_cpu_ns,
                    record->resume_guest_insns,
                    record->resume_irq_requests,
                    record->resume_irq_accepts,
                    record->resume_irq_enter,
                    record->resume_irq_return,
                    record->resume_trap_enter,
                    record->resume_trap_return,
                    record->resume_first_pc,
                    record->resume_last_pc,
                    record->retry_ns, record->retry_cpu_ns, record->retries,
                    record->pc, record->addr, record->mr_offset,
                    record->size, record->write, record->value,
                    record->mr_name);
        }
    }
    for (uint64_t seq = first; seq < kept; seq++) {
        TC4xTimelineRecord *record = &records[seq % record_capacity];
        const char *kind = record->kind < ARRAY_SIZE(kind_names) &&
                           kind_names[record->kind] ?
                           kind_names[record->kind] : "?";
        const char *name = record->kind <= TC4X_TL_GUEST_RETURN &&
                           record->id < pair_count ?
                           pairs[record->id].name : "";

        fprintf(stream,
                "{\"seq\":%" PRIu64 ",\"host_ns\":%" PRId64
                ",\"host_raw_ns\":%" PRId64
                ",\"thread_cpu_ns\":%" PRId64 ",\"thread_id\":%d"
                ",\"virtual_ns\":%" PRId64 ",\"cpu\":%d,"
                "\"kind\":\"%s\",\"id\":%u,\"name\":\"%s\","
                "\"pc\":\"%08x\",\"a0\":%" PRIu64 ",\"a1\":%" PRIu64
                ",\"a2\":%" PRIu64 ",\"a3\":%" PRIu64 "}\n",
                record->seq, record->host_ns, record->host_raw_ns,
                record->thread_cpu_ns, record->thread_id,
                record->virtual_ns,
                record->cpu, kind, record->id, name, record->pc,
                record->a0, record->a1, record->a2, record->a3);
    }
    fclose(stream);
}

static void __attribute__((destructor)) tc4x_timeline_fini(void)
{
    if (!tc4x_timeline_is_enabled) {
        return;
    }
    sfr_track_dump();
    timeline_dump();
    if (sfr_first) {
        g_hash_table_destroy(sfr_first);
        sfr_first = NULL;
    }
    g_free(records);
    g_free(mmio_records);
    g_free(timeline_path);
}

/*
 * Instrument scalar peripheral accesses in TriCore-generated code only.
 * A failed access skips the completion helper. Do not carry its sample
 * over to the next instruction or issue a second device transaction.
 */
void HELPER(tc4x_mmio_begin)(CPUTriCoreState *env, uint32_t pc,
                             uint32_t addr, uint32_t size, uint32_t write)
{
    CPUState *cpu = env_cpu(env);

    if (addr < 0xe0000000u) {
        tc4x_timeline_mmio_cancel(cpu);
        return;
    }
    tc4x_timeline_mmio_set_pc(cpu, pc);
    if (tc4x_timeline_mmio_begin(cpu, addr, 0, size, write)) {
        hwaddr offset, len = size;
        MemoryRegion *mr = address_space_translate(cpu_get_address_space(cpu, 0),
            addr, &offset, &len, write, MEMTXATTRS_UNSPECIFIED);

        tc4x_timeline_mmio_resolve_done(cpu, memory_region_name(mr), offset);
    }
}

void HELPER(tc4x_mmio_end)(CPUTriCoreState *env, uint64_t value)
{
    CPUState *cpu = env_cpu(env);

    if (tc4x_timeline_mmio_active(cpu)) {
        TC4xMmioPending *pending = &mmio_pending[cpu->cpu_index];

        pending->value = extract64(value, 0, pending->size * 8);
        /* The first-access table is shared by all six vCPUs. */
        BQL_LOCK_GUARD();
        tc4x_timeline_mmio_end(cpu);
    }
}
