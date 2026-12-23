/* TC4Z board contracts from the device SFR map and application linker map. */
#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qemu/bswap.h"
#include "qemu/sockets.h"

#define CPU_BASE(n) (0xF8800000ULL + (n) * 0x40000)
#define CPU_PC(n) (CPU_BASE(n) + 0x1FE08)
#define CPU_CORE_ID(n) (CPU_BASE(n) + 0x1FE1C)
#define CPU_BOOTCON(n) (CPU_BASE(n) + 0x1FE60)

/* Early archived devices reset their unimplemented LMU APU array to zero.
 * These peripheral migration fixtures need readable test RAM after import.
 * Initialize the source exactly as boot software would, before storing data;
 * do not alter migrated permissions or RAM in the destination model. */
static QTestState *tc4z_migration_source_init(const char *var,
                                             const char *extra_args,
                                             QList *capabilities,
                                             bool do_connect)
{
    QTestState *s = qtest_init_ext(var, extra_args, capabilities, do_connect);
    static const uint32_t reset_apu[] = {
        0x10000003, 0, UINT32_MAX, UINT32_MAX,
        0x00ff00ff, 0x00ff00ff, 0, 0xdfffffc0,
    };

    if (var && do_connect) {
        for (unsigned bank = 0; bank < 6; bank++) {
            uint64_t cfg = 0xfb000000ULL + bank * 0x10000;

            if (!qtest_readl(s, cfg + 0x80) &&
                !qtest_readl(s, cfg + 0x88) && !qtest_readl(s, cfg + 0x9c)) {
                qtest_writel(s, cfg + 0x70, 0);
                for (unsigned word = 0; word < G_N_ELEMENTS(reset_apu); word++) {
                    qtest_writel(s, cfg + 0x300 + word * 4, reset_apu[word]);
                }
            }
        }
    }
    return s;
}

static void test_cbs_no_tool(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t iosr = 0xfa180088;

    for (unsigned byte = 0; byte < 4; byte++) {
        g_assert_cmphex(qtest_readb(s, iosr + byte), ==, 0);
        qtest_writeb(s, iosr + byte, 0xff);
    }
    for (unsigned half = 0; half < 4; half += 2) {
        g_assert_cmphex(qtest_readw(s, iosr + half), ==, 0);
        qtest_writew(s, iosr + half, 0xffff);
    }
    qtest_writel(s, iosr, 0xffffffff);
    g_assert_cmphex(qtest_readl(s, iosr), ==, 0);
    qtest_writel(s, iosr, 1 << 6); /* CW_ACK with no host write pending. */
    g_assert_cmphex(qtest_readl(s, iosr), ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, iosr), ==, 0);
    qtest_quit(s);
}

static void test_memory(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-device loader,addr=0xd0000100,data=0x12345678,data-len=4,cpu-num=3 "
        "-device loader,addr=0xc0000100,data=0xabcdef01,data-len=4,cpu-num=4");

    for (unsigned core = 0; core < 6; core++) {
        for (unsigned bank = 1; bank <= 3; bank++) {
            uint64_t cusid = CPU_BASE(core) + bank * 0x10000 + 0xfe50;
            uint64_t coreid = CPU_BASE(core) + bank * 0x10000 + 0xfe1c;
            /* Disabled virtualization: HRB/HRHV return a bus error. qtest
             * reads the zero response; the ISA fixture checks DSE/DAE. */
            g_assert_cmphex(qtest_readl(s, coreid), ==, bank == 1 ? 0x100 | core : 0);
            qtest_writel(s, coreid, 0xffffffff);
            g_assert_cmphex(qtest_readl(s, coreid), ==, bank == 1 ? 0x100 | core : 0);
            g_assert_cmphex(qtest_readl(s, cusid), ==, bank == 1 ? core : 0);
            qtest_writel(s, cusid, 7);
            g_assert_cmphex(qtest_readl(s, cusid), ==, bank == 1 ? core : 0);
        }
    }

    /* CPU-local scratchpads must refer to the selected core, not CPU0. */
    g_assert_cmphex(qtest_readl(s, 0x40000100), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, 0x70000100), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x30100100), ==, 0xabcdef01);
    g_assert_cmphex(qtest_readl(s, 0x70100100), ==, 0);

    qtest_writel(s, 0x90500100, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, 0xB0500100), ==, 0xdeadbeef);
    qtest_writel(s, 0xB0480100, 0xaabbccdd);
    g_assert_cmphex(qtest_readl(s, 0x90480100), ==, 0xaabbccdd);
    for (unsigned core = 0; core < 6; core++) {
        uint64_t offset = core * 0x80000;
        qtest_writel(s, 0xB0000040 + offset, 0x11000000 | core);
        g_assert_cmphex(qtest_readl(s, 0x90000040 + offset), ==,
                        0x11000000 | core);
    }
    g_assert_cmphex(qtest_readl(s, 0x80001000), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, 0x82001000), ==, UINT32_MAX);
    qtest_writel(s, 0xA0011000, 0x11223344);
    g_assert_cmphex(qtest_readl(s, 0x80011000), ==, 0x11223344);
    qtest_writel(s, 0xA2011000, 0x55667788);
    g_assert_cmphex(qtest_readl(s, 0x82011000), ==, 0x55667788);
    g_assert_cmphex(qtest_readl(s, 0x80011000), ==, 0x11223344);
    qtest_writel(s, 0xAE400200, 0x24681357);
    g_assert_cmphex(qtest_readl(s, 0xAE400200), ==, 0x24681357);
    qtest_quit(s);
}

static void test_core_release_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z,boot-entry=0xa0010000");

    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmphex(qtest_readl(s, CPU_CORE_ID(core)), ==, 0x100 | core);
        g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(core)), ==, core != 0);
    }
    qtest_writel(s, CPU_PC(3), 0x80600000);
    qtest_writel(s, CPU_BOOTCON(3), 0);
    g_assert_cmphex(qtest_readl(s, CPU_PC(3)), ==, 0x80600000);
    qtest_writel(s, CPU_BOOTCON(3), 1);
    g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 0);
    /* A repeated release must not rewind a running CPU's PC. */
    qtest_writel(s, CPU_PC(3), 0x80600100);
    qtest_writel(s, CPU_BOOTCON(3), 0);
    g_assert_cmphex(qtest_readl(s, CPU_PC(3)), ==, 0x80600000);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xA0010000);
    g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 1);
    g_assert_cmphex(qtest_readl(s, CPU_CORE_ID(3)), ==, 0x103);
    qtest_quit(s);
}

static void wait_kernel_reset(QTestState *s, unsigned core, uint32_t status)
{
    gint64 deadline = g_get_monotonic_time() + G_TIME_SPAN_SECOND * 5;

    qtest_clock_step(s, 1);
    while (qtest_readl(s, CPU_BASE(core) + 0xd000) != status) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
}

static void test_cpu_kernel_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    uint32_t pcs[6];

    qtest_writel(s, 0xf0060128, 0xdeadbeef);
    qtest_writel(s, 0xf2000000, 0);
    for (unsigned core = 0; core < 6; core++) {
        pcs[core] = core ? 0xa0011000 + 0x100 * core : 0xa0010000;
        qtest_writel(s, CPU_PC(core), pcs[core]);
        qtest_writel(s, CPU_BOOTCON(core), 0);
        qtest_writel(s, CPU_BASE(core) + 0x1fe14, 8);
        qtest_writel(s, 0xb0001000 + core * 0x80000, 0xaabbcc00 + core);
    }
    qtest_clock_step(s, 137); /* STM at 50 MHz: six ticks and 17 ns phase. */
    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core) + 0xd000;
        unsigned first = (core & 1) ? 4 : 0;

        qtest_writel(s, base + first, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + first), ==, 1);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x1fe14), ==, 8);
        qtest_writeb(s, base + 4 - first, 1); /* Only aligned word writes. */
        g_assert_cmphex(qtest_readl(s, base + 4 - first), ==, 0);
        qtest_writel(s, base + 4 - first, 1);
        wait_kernel_reset(s, core, 4);
        g_assert_cmphex(qtest_readl(s, base + 4), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x1fe14), ==, 0);
        g_assert_cmphex(qtest_readl(s, CPU_PC(core)), ==, 0xa0010000);
        g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(core)), ==, core != 0);
        for (unsigned other = core + 1; other < 6; other++) {
            g_assert_cmphex(qtest_readl(s, CPU_PC(other)), ==, pcs[other]);
            g_assert_cmphex(qtest_readl(s, CPU_BASE(other) + 0x1fe14), ==, 8);
        }
        g_assert_cmphex(qtest_readl(s, 0xb0001000 + core * 0x80000), ==,
                        0xaabbcc00 + core);
        qtest_writel(s, base, 0);
        g_assert_cmphex(qtest_readl(s, base), ==, 4); /* Status is read-only. */
        qtest_writel(s, base + 8, 0);
        g_assert_cmphex(qtest_readl(s, base), ==, 4);
        qtest_writel(s, base + 8, 1);
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
    }
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmpuint(qtest_readl(s, CPU_BASE(core) + 0x20), ==, 7);
    }
    qtest_clock_step(s, 17); /* 137 + six reset deferrals + 17 = 160 ns. */
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(3) + 0x20), ==, 8);
    g_assert_cmphex(qtest_readl(s, 0xf0060128), ==, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, 0xf0060104), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0xf2000000), ==, 0);

    qtest_set_irq_in(s, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 1);
    wait_kernel_reset(s, 3, 2);
    qtest_writel(s, CPU_BASE(3) + 0xd008, 1);
    qtest_set_irq_in(s, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 1);
    qtest_clock_step(s, 10);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(3) + 0xd000), ==, 0);
    qtest_set_irq_in(s, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 0);
    qtest_set_irq_in(s, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 1);
    wait_kernel_reset(s, 3, 2);
    qtest_writel(s, CPU_BASE(3) + 0xd000, 1);
    qtest_writel(s, CPU_BASE(3) + 0xd004, 1);
    wait_kernel_reset(s, 3, 6);
    qtest_writel(s, CPU_BASE(3) + 0xd000, 1);
    qtest_writel(s, CPU_BASE(3) + 0xd004, 1);
    qtest_system_reset(s);
    qtest_clock_step(s, 10);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(3) + 0xd000), ==, 0);
    qtest_quit(s);
}

static void test_mpu_registers(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core) + 0x10000;

        for (unsigned range = 0; range < 24; range++) {
            qtest_writel(s, base + 0xc000 + range * 8, 0xb0000007 + core * 8);
            g_assert_cmphex(qtest_readl(s, base + 0xc000 + range * 8), ==,
                            0xb0000000 + core * 8);
        }
        for (unsigned range = 0; range < 16; range++) {
            qtest_writel(s, base + 0xd004 + range * 8, 0x8000101f + core * 32);
            g_assert_cmphex(qtest_readl(s, base + 0xd004 + range * 8), ==,
                            0x80001000 + core * 32);
        }
        for (unsigned set = 0; set < 8; set++) {
            uint64_t enable = base + 0xe000 + (set % 4) * 4 +
                              (set >= 4 ? 0x40 : 0);

            qtest_writel(s, enable, UINT32_MAX);
            qtest_writel(s, enable + 0x10, UINT32_MAX);
            qtest_writel(s, enable + 0x20, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, enable), ==, 0xffff);
            g_assert_cmphex(qtest_readl(s, enable + 0x10), ==, 0xffffff);
            g_assert_cmphex(qtest_readl(s, enable + 0x20), ==, 0xffffff);
        }
        qtest_writel(s, base + 0xc0c0, UINT32_MAX);
        qtest_writel(s, base + 0xd080, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0xc0c0), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0xd080), ==, 0);
        qtest_writeb(s, base + 0xe011, 0x12);
        g_assert_cmphex(qtest_readl(s, base + 0xe010), ==, 0xff12ff);
        qtest_writel(s, base + 0xfe14, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0xfe14), ==, 0x3001f);
    }
    qtest_system_reset(s);
    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core) + 0x10000;

        g_assert_cmphex(qtest_readl(s, base + 0xfe14), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0xc000), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0xd004), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0xe04c), ==, 0);
    }
    qtest_quit(s);
}

static void test_tps_timers(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core) + 0x1e400;

        qtest_writel(s, base, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
        for (unsigned n = 0; n < 3; n++) {
            qtest_writel(s, base + 4 + n * 4, 100 + 50 * n + core);
        }
    }
    /* Non-zero timers count CPU clocks even with trap reporting disabled. */
    qtest_clock_step(s, 990);
    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core) + 0x1e400;

        for (unsigned n = 0; n < 3; n++) {
            g_assert_cmpuint(qtest_readl(s, base + 4 + n * 4), ==,
                             1 + 50 * n + core);
        }
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
    }
    qtest_clock_step(s, 10);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(0) + 0x1e400), ==, 0x20001);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(1) + 0x1e400), ==, 0);
    qtest_clock_step(s, 1050);
    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core) + 0x1e400;

        g_assert_cmphex(qtest_readl(s, base), ==, 0x20007);
        qtest_writel(s, base, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x20007);
        qtest_writel(s, base + 4, 0);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x20006);
        qtest_writeb(s, base + 8, 10);
        g_assert_cmpuint(qtest_readl(s, base + 8), ==, 10);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x20004);
        qtest_writew(s, base + 12, 0);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x20000);
    }
    qtest_clock_step(s, 100);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(0) + 0x1e400), ==, 0x20002);
    qtest_system_reset(s);
    for (unsigned core = 0; core < 6; core++) {
        for (unsigned n = 0; n < 4; n++) {
            g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x1e400 + n * 4),
                            ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_tps_clock(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t timer = CPU_BASE(0) + 0x1e404;
    const uint32_t power = 1u << 19;

    qtest_writel(s, timer, 1000);
    /* Frequent reads must not throw away the fraction of a clock cycle. */
    for (unsigned n = 1; n <= 100; n++) {
        qtest_clock_step(s, 1);
        g_assert_cmpuint(qtest_readl(s, timer), ==, 1000 - n / 10);
    }
    qtest_writel(s, 0xF0064200, power | 400);
    qtest_writel(s, 0xF0064400, 0x10002); /* CPU clock = RAMP = 100 MHz */
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, timer), ==, 890);
    qtest_writel(s, 0xF0064200, power | (1u << 16) | 400); /* 400 MHz */
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, timer), ==, 490);
    qtest_writel(s, 0xF0064200, 400); /* Stop clock */
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, timer), ==, 490);
    qtest_writel(s, 0xF0064200, power | 400); /* Resume at 100 MHz */
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, timer), ==, 390);
    qtest_quit(s);
}

static void test_scu_trap_routing(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t b = 0xf00240e8;

    qtest_irq_intercept_out_named(s, "/machine/soc/scu-trap", "nmi");
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x3f7);
    g_assert_cmphex(qtest_readl(s, b + 0x38), ==, 0x1e7);
    qtest_writel(s, b + 0x14, UINT32_MAX); /* Group 1 disabled */
    g_assert_cmphex(qtest_readl(s, b + 0x34), ==, 0);
    qtest_writeb(s, b + 9, 2); /* Group 0 sets SWT */
    g_assert_cmphex(qtest_readl(s, b + 0x34), ==, 0x200);
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmpint(qtest_get_irq(s, core), ==, core == 0);
        qtest_writel(s, b + 0x38 + core * 4, 0x1f7);
        g_assert_true(qtest_get_irq(s, core));
    }
    qtest_writel(s, b + 0x34, 0); /* STAT is read-only */
    g_assert_cmphex(qtest_readl(s, b + 0x34), ==, 0x200);
    qtest_writel(s, b + 0x18, 0x200); /* Group 1 cannot clear it yet */
    g_assert_true(qtest_get_irq(s, 0));
    qtest_writel(s, b + 0x10, 0x200);
    qtest_writeb(s, b + 0x19, 2);
    for (unsigned core = 0; core < 6; core++) {
        g_assert_false(qtest_get_irq(s, core));
    }
    /* Hardware event capture is independent of per-CPU masks. */
    qtest_set_irq_in(s, "/machine/soc/scu-trap", "trap", 4, 1);
    qtest_set_irq_in(s, "/machine/soc/scu-trap", "trap", 4, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x34), ==, 0x10);
    g_assert_false(qtest_get_irq(s, 0));
    qtest_writel(s, b + 0x38, 0x3e7);
    g_assert_true(qtest_get_irq(s, 0));
    qtest_writel(s, b + 0xc, 0x10);
    g_assert_false(qtest_get_irq(s, 0));
    qtest_set_irq_in(s, "/machine/soc/scu-trap", "trap", 3, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x34), ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x3f7);
    g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 0);
    for (unsigned core = 0; core < 6; core++) {
        g_assert_false(qtest_get_irq(s, core));
        g_assert_cmphex(qtest_readl(s, b + 0x38 + core * 4), ==,
                        core == 0 ? 0x1e7 : 0x3f7);
    }
    qtest_quit(s);
}

#define WTU_CTRLA(n) (0xf0000000ULL + ((n) < 6 ? 0x3c + (n) * 0x30 : \
                                     (n) == 6 ? 0x174 : 0x1a8))

static void wtu_config(QTestState *s, unsigned n, uint32_t config)
{
    uint64_t a = WTU_CTRLA(n);
    uint32_t pw = (qtest_readl(s, a) ^ 0xfe) & 0xfffe;

    qtest_writel(s, a, pw);
    g_assert_cmphex(qtest_readl(s, a) & 1, ==, 0);
    qtest_writel(s, a + 4, config);
    qtest_writel(s, a, 1);
}

#define SMU_SAFE(n) (0xf0029000ULL + (n) * 0x500)
#define SMU_GROUP(n, g) (SMU_SAFE(n) + 0x80 + (g) * 0x24)
#define SMU_SRC(n) (0xf44332c0ULL + (n) * 4)

static void smu_config(QTestState *s, unsigned unit, unsigned group,
                       unsigned bit, unsigned reaction)
{
    qtest_writel(s, SMU_SAFE(unit) + 0x1c, 0xbc);
    for (unsigned r = 0; r < 4; r++) {
        uint64_t address = SMU_GROUP(unit, group) + r * 4;
        uint32_t value = qtest_readl(s, address) & ~(1u << bit);

        qtest_writel(s, address, value | (((reaction >> r) & 1u) << bit));
    }
    qtest_writel(s, SMU_SAFE(unit) + 0x1c, 0);
}

static void test_smu_config(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned n = 0; n < 2; n++) {
        uint64_t b = SMU_SAFE(n);

        g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 0x3fff00 | (n ? 0 : 3));
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(n, 8)), ==, n ? 0 : 0x7f);
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(n, 10) + 0x10), ==,
                        n ? 0 : 0xc0000);
        qtest_writel(s, b + 0x14, UINT32_MAX); /* Locked */
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
        qtest_writeb(s, b + 0x1c, 0xbc); /* Writes require a full word */
        g_assert_cmphex(qtest_readl(s, b + 0x1c), ==, 0);
        qtest_writel(s, b + 0x1c, 0xbc);
        qtest_writel(s, b + 0x14, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0xe0fbe777);
        for (unsigned g = 0; g < 17; g++) {
            uint64_t a = SMU_GROUP(n, g);

            for (unsigned r = 0; r < 6; r++) {
                uint32_t v = 0x80000001u ^ (n << 24) ^ (g << 16) ^ (r << 8);

                qtest_writel(s, a + r * 4, v);
                g_assert_cmphex(qtest_readl(s, a + r * 4), ==, v);
                g_assert_cmphex(qtest_readb(s, a + r * 4 + 3), ==, v >> 24);
            }
            qtest_writel(s, a + 0x20, 0x12345678);
            g_assert_cmphex(qtest_readl(s, a + 0x20), ==, 0x12345678);
        }
        qtest_writel(s, b + 0x1c, 0xffbc); /* Permanent lock */
        qtest_writel(s, b + 0x1c, 0xbc);
        qtest_writel(s, b + 0x14, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x1c), ==, 0xffbc);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0xe0fbe777);
        qtest_writel(s, b, 0x10); /* SSM1 enabled */
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 4);
        qtest_writel(s, b, 0x10); /* Cannot START twice */
        g_assert_cmphex(qtest_readl(s, b + 4) & 0x1ff, ==, 0x110);
        qtest_writel(s, b, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 5);
        g_assert_cmphex(qtest_readl(s, b), ==, 0);
        qtest_writel(s, b + 0x20, 0); /* DBG is read-only */
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 5);
    }
    qtest_system_reset(s);
    for (unsigned n = 0; n < 2; n++) {
        g_assert_cmphex(qtest_readl(s, SMU_SAFE(n) + 0x1c), ==, 0);
        g_assert_cmphex(qtest_readl(s, SMU_SAFE(n) + 0x20), ==, 0);
        qtest_writel(s, SMU_SAFE(n), 0x10); /* SSM1 disabled by default */
        g_assert_cmphex(qtest_readl(s, SMU_SAFE(n) + 4), ==, 0x110);
    }
    qtest_quit(s);
}

static void test_smu_software_irq(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned n = 0; n < 2; n++) {
        uint64_t b = SMU_SAFE(n), a = SMU_GROUP(n, 10);

        smu_config(s, n, 10, 0, 2);
        smu_config(s, n, 10, 1, 3);
        smu_config(s, n, 10, 15, 4);
        qtest_writel(s, b + 0x1c, 0xbc);
        qtest_writel(s, b + 0x14, 0x275); /* IGCS0=5, IGCS1=7, IGCS2=2 */
        qtest_writel(s, b + 0x1c, 0);
        qtest_writel(s, b, 6); /* CMD software alarm unavailable in START */
        g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x106);
        g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0);
        qtest_writel(s, a + 0x18, 1); /* START alarm emulation */
        g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 5);
        g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x10);
        for (unsigned i = 0; i < 3; i++) {
            g_assert_cmpint(!!(qtest_readl(s, SMU_SRC(n * 3 + i)) & (1u << 24)),
                            ==, i != 1);
        }
        qtest_writel(s, a + 0x18, 1); /* Same alarm status: ignored, no AEM */
        g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 5);
        qtest_writel(s, b, 0); /* RUN */
        qtest_writel(s, a + 0x18, 4); /* Direct alarm emulation disallowed */
        g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 1);
        qtest_writel(s, b, 0x16); /* New alarm, IRQ0/2 blocked; IRQ1 executes */
        g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x50007);
        g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x20);
        qtest_writel(s, b + 0x54, UINT32_MAX);
        qtest_writel(s, b, 5);
        qtest_writel(s, a + 0x18, 1);
        qtest_writel(s, a + 0x18, 2); /* ASCE consumed by previous write */
        g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 2);
        qtest_writel(s, b, 6);
        g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 5);
        qtest_writel(s, b, 0xf6);
        g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 7);
        g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0x8003);
        qtest_writel(s, b + 0x50, UINT32_MAX); /* AEX read-only */
        g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 7);
    }
    qtest_quit(s);
}

static void test_smu_cpu_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const unsigned vectors[] = { 0, 1, 2, 4, 8, 16, 31 };
    uint64_t elapsed = 137;

    qtest_clock_step(s, elapsed);
    qtest_writel(s, 0xf0060128, 0xdeadbeef);
    qtest_writel(s, 0xf2000000, 0);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = SMU_SAFE(unit);
        unsigned count = 0;

        qtest_writel(s, b, 0); /* RUN: software alarms are available. */
        for (unsigned set = 0; set < 2; set++) {
            smu_config(s, unit, 10, 0, set ? 15 : 7);
            for (unsigned v = 0; v < G_N_ELEMENTS(vectors); v++) {
                unsigned vector = vectors[v];

                for (unsigned core = 0; core < 6; core++) {
                    qtest_writel(s, CPU_BASE(core) + 0xd008, 1);
                    qtest_writel(s, CPU_PC(core), 0xa0012000 + core * 0x100);
                    qtest_writel(s, CPU_BOOTCON(core), 0);
                    qtest_writel(s, CPU_BASE(core) + 0x1fe14, 8);
                    qtest_writel(s, 0xb0001000 + core * 0x80000, 0xabc000 + core);
                }
                qtest_writel(s, b + 0x1c, 0xbc);
                qtest_writel(s, b + 0x14, vector << (set ? 19 : 13));
                qtest_writel(s, b + 0x1c, 0);
                qtest_writel(s, b + 0x14, UINT32_MAX); /* Locked write ignored. */
                qtest_writel(s, b, 5);
                qtest_writel(s, SMU_GROUP(unit, 10) + 0x18, 1);
                qtest_writel(s, b, 6);
                for (unsigned core = 1; core < 6; core++) {
                    if (vector & (1u << (core - 1))) {
                        wait_kernel_reset(s, core, 2);
                        elapsed++;
                    }
                }
                qtest_clock_step(s, 1);
                elapsed++;
                if (vector) {
                    count++;
                    g_assert_cmphex(qtest_readl(s, SMU_GROUP(unit, 10) + 0x1c),
                                    ==, 1);
                }
                for (unsigned core = 0; core < 6; core++) {
                    bool reset = core && (vector & (1u << (core - 1)));

                    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0xd000),
                                    ==, reset ? 2 : 0);
                    g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(core)), ==, reset);
                    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x1fe14),
                                    ==, reset ? 0 : 8);
                    g_assert_cmphex(qtest_readl(s, CPU_PC(core)), ==,
                                    reset || !core ? 0xa0010000 :
                                    0xa0012000 + core * 0x100);
                    g_assert_cmpuint(qtest_readl(s, CPU_BASE(core) + 0x20),
                                     ==, elapsed / 20);
                    g_assert_cmphex(qtest_readl(s, 0xb0001000 + core * 0x80000),
                                    ==, 0xabc000 + core);
                    qtest_writel(s, CPU_BASE(core) + 0xd008, 1);
                }
                g_assert_cmphex(qtest_readl(s, b + 0x28), ==, count << 4);
                g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0); /* No AEX gate. */
                g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0); /* RESET0/1 only. */
                qtest_writel(s, b, 6); /* Latched alarm cannot execute twice. */
                qtest_clock_step(s, 1);
                elapsed++;
                g_assert_cmphex(qtest_readl(s, b + 0x28), ==, count << 4);
                for (unsigned core = 0; core < 6; core++) {
                    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0xd000), ==, 0);
                }
            }
        }
    }
    g_assert_cmphex(qtest_readl(s, 0xf0060128), ==, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, 0xf0060104), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0xf0060120), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xf0060124), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xf2000000), ==, 0);
    qtest_quit(s);
}

static void test_smu_watchdog_nmi(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = SMU_SAFE(0), a = SMU_GROUP(0, 8);

    qtest_irq_intercept_out_named(s, "/machine/soc/scu-trap", "nmi");
    qtest_writel(s, WTU_CTRLA(0), 0); /* Invalid password -> actual WTU AE */
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 1);
    g_assert_cmphex(qtest_readl(s, SMU_GROUP(1, 8) + 0x18), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x200);
    g_assert_cmphex(qtest_readl(s, 0xf002411c), ==, 0x10);
    g_assert_true(qtest_get_irq(s, 0));
    qtest_writel(s, b, 5);
    qtest_writel(s, a + 0x18, 1); /* Source active, cannot clear */
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 1);
    wtu_config(s, 0, 0xfffc0001);
    qtest_writel(s, b, 5);
    qtest_writel(s, a + 0x18, 1); /* Default START WDT alarm stays latched */
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 1);
    qtest_writel(s, b, 0);
    qtest_writel(s, b, 5);
    qtest_writel(s, a + 0x18, 1);
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0);
    qtest_writel(s, 0xf00240f4, 0x10);
    qtest_writel(s, WTU_CTRLA(1), 0); /* NMI reaction still blocked by AEX */
    g_assert_cmphex(qtest_readl(s, 0xf002411c), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x02000200);
    qtest_writel(s, b + 0x54, UINT32_MAX);
    smu_config(s, 1, 8, 3, 13); /* SAFE1 NMI1 -> SCU SMUTP3 */
    qtest_writel(s, 0xf0024124, 0x377); /* CPU1 receives SMUTP3 */
    qtest_writel(s, WTU_CTRLA(3), 0);
    g_assert_cmphex(qtest_readl(s, 0xf002411c), ==, 0x90);
    g_assert_true(qtest_get_irq(s, 0));
    g_assert_true(qtest_get_irq(s, 1));
    g_assert_cmphex(qtest_readl(s, SMU_SAFE(1) + 0x50), ==, 0x1000);
    /* Native SMU RUN state also controls WTU unlock restriction. */
    wtu_config(s, 5, 0xfffc0041);
    qtest_writel(s, WTU_CTRLA(5), 0xf8);
    g_assert_cmphex(qtest_readl(s, WTU_CTRLA(5)) & 1, ==, 0);
    qtest_quit(s);
}

static void test_smu_level_alarm(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = SMU_SAFE(1), a = SMU_GROUP(1, 16);

    wtu_config(s, 0, 0xfffc0001);
    wtu_config(s, 7, 0xfffc0001);
    smu_config(s, 1, 16, 31, 13);
    qtest_set_irq_in(s, "/machine/soc/smu", "sf", 543, 1);
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0); /* Ignored in START */
    qtest_writel(s, b, 0); /* Held alarm picked up upon RUN */
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x1000);
    qtest_clock_step(s, 19);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x1000);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x10001000);
    qtest_writel(s, b, 5);
    qtest_writel(s, a + 0x18, 0x80000000);
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0x80000000);
    qtest_set_irq_in(s, "/machine/soc/smu", "sf", 543, 0);
    qtest_writel(s, b, 5);
    qtest_writel(s, a + 0x18, 0x80000000);
    qtest_writel(s, b + 0x54, UINT32_MAX);
    qtest_set_irq_in(s, "/machine/soc/smu", "sf", 543, 1);
    qtest_set_irq_in(s, "/machine/soc/smu", "sf", 543, 0); /* Pulse, no AEM */
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x1000);
    qtest_writel(s, b, 5);
    qtest_writel(s, a + 0x18, 0x80000000);
    qtest_writel(s, b + 0x54, UINT32_MAX);
    qtest_writel(s, 0xf0064200, (1u << 19) | 100);
    qtest_writel(s, 0xf0064400, 0x10002); /* Select ramp source at 100 MHz */
    qtest_writel(s, 0xf0064200, 100); /* fSPB stopped */
    qtest_set_irq_in(s, "/machine/soc/smu", "sf", 543, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0);
    qtest_writel(s, 0xf0064200, (1u << 19) | 100);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x1000);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0x10001000);
    qtest_quit(s);
}

static void test_smu_counter(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = SMU_SAFE(1), a = SMU_GROUP(1, 10);

    smu_config(s, 1, 10, 0, 5);
    qtest_writel(s, b, 0);
    for (unsigned n = 0; n < 4096; n++) {
        qtest_writel(s, b, 6);
        qtest_writel(s, b, 5);
        qtest_writel(s, a + 0x18, 1);
        qtest_writel(s, b + 0x54, UINT32_MAX);
        if (n == 4094) {
            g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0xfff0);
        }
    }
    g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x8000fff0);
    qtest_writel(s, b + 0x28, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x8000fff0);
    qtest_quit(s);
}

static void smu_rt_setup(QTestState *s, unsigned unit, uint32_t rtc)
{
    uint64_t b = SMU_SAFE(unit);

    qtest_writel(s, b + 0x1c, 0xbc);
    qtest_writel(s, b + 0x18, rtc);
    qtest_writel(s, b + 0x30, 0x002a000a); /* RT0: SF10.0 / SF10.1 */
    qtest_writel(s, b + 0x34, 0x002a000a);
    qtest_writel(s, b + 0x38, 0x004a004a); /* RT1: SF10.2, repeated mapping */
    qtest_writel(s, b + 0x3c, 0x004a004a);
    qtest_writel(s, b + 0x14, 1); /* IGCS0 -> IRQ0 */
    qtest_writel(s, b + 0x1c, 0);
    qtest_writel(s, b, 0);
}

static void test_smu_recovery(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned n = 0; n < 2; n++) {
        uint64_t b = SMU_SAFE(n), a = SMU_GROUP(n, 10);

        smu_rt_setup(s, n, 0xa03); /* Ten fBACK/2 ticks = 200 ns */
        smu_config(s, n, 10, 0, 5);
        smu_config(s, n, 10, 1, 5);
        smu_config(s, n, 10, 18, 2);
        qtest_writel(s, b, 6);
        g_assert_cmphex(qtest_readl(s, b + 4) & 0xf0000, ==, 0x10000);
        qtest_clock_step(s, 50);
        qtest_writel(s, b, 0x16); /* New event while RT0 busy, no restart */
        g_assert_cmphex(qtest_readl(s, b + 4) & 0xf0000, ==, 0x30000);
        qtest_writel(s, b, 0x26); /* RT1 starts even with no IRQ/NMI reaction */
        g_assert_cmphex(qtest_readl(s, b + 4) & 0xf0000, ==, 0x70000);
        qtest_writel(s, b + 0x1c, 0xbc);
        qtest_writel(s, b + 0x18, 0x1403); /* RTD cannot change while running */
        g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 0xa03);
        qtest_clock_step(s, 50);
        qtest_writel(s, b, 0x14); /* Stop RT1 only */
        g_assert_cmphex(qtest_readl(s, b + 4) & 0xf0100, ==, 0x30000);
        qtest_writel(s, b, 0x14); /* Already stopped -> command error */
        g_assert_cmphex(qtest_readl(s, b + 4) & 0x1ff, ==, 0x114);
        qtest_clock_step(s, 99);
        g_assert_cmphex(qtest_readl(s, a + 0x18) & 0xc0000, ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0x40007);
        g_assert_cmphex(qtest_readl(s, b + 4) & 0xf0000, ==, 0x20000);
        g_assert_true(qtest_readl(s, SMU_SRC(n * 3)) & (1u << 24));
        g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x20);
        qtest_writel(s, b + 4, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, b + 4) & 0xf0000, ==, 0x20000);
        qtest_writel(s, b + 4, 0); /* RTME clears on zero; cannot be set by SW */
        g_assert_cmphex(qtest_readl(s, b + 4), ==, 0);
        qtest_writel(s, b + 0x18, 0x1403);
        g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 0x1403);
        qtest_clock_step(s, 200);
        g_assert_cmphex(qtest_readl(s, a + 0x18) & 0x80000, ==, 0);
    }
    /* Reset mapping: CPU3/4 watchdogs share RT1 and escalate after 327660 ns. */
    qtest_system_reset(s);
    /* Observe the timeout alarm before an application reset clears SF state.
     * Default SMM reset delivery is covered by smm-watchdog-application-reset. */
    qtest_writel(s, 0xf0060114, 0);
    qtest_writel(s, WTU_CTRLA(3), 0);
    qtest_writel(s, WTU_CTRLA(4), 0);
    g_assert_cmphex(qtest_readl(s, SMU_SAFE(0) + 4) & 0xf0000, ==, 0xc0000);
    qtest_clock_step(s, 327659);
    g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 10) + 0x18), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 10) + 0x18), ==, 0x80000);
    g_assert_cmphex(qtest_readl(s, SMU_SAFE(0) + 0x58), ==, 0x130a);
    g_assert_cmphex(qtest_readl(s, SMU_SAFE(0) + 0x28), ==, 0x20);
    g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 10) + 0x1c), ==, 0); /* START */
    g_assert_cmphex(qtest_readl(s, 0xf0060120), ==, 0x26a);
    g_assert_cmphex(qtest_readl(s, 0xf0060104), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0xf00600fc), ==, 0);
    qtest_quit(s);
}

static void test_smu_recovery_dividers(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = SMU_SAFE(1), a = SMU_GROUP(1, 10);

    smu_rt_setup(s, 1, 0x301);
    smu_config(s, 1, 10, 18, 14); /* RT0 timeout -> RESET1 request */
    for (unsigned pre = 0; pre < 8; pre++) {
        uint64_t ns = 30 * (2u << pre);

        qtest_writel(s, b + 0x1c, 0xbc);
        qtest_writel(s, b + 0x18, 0x301 | (pre << 2));
        qtest_writel(s, b, 5);
        qtest_writel(s, a + 0x18, UINT32_MAX);
        qtest_writel(s, b, 6);
        qtest_clock_step(s, ns - 1);
        g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 1);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0x40001);
        g_assert_cmphex(qtest_readl(s, a + 0x1c), ==, 0x40001);
        g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0x120a0000);
        g_assert_cmphex(qtest_readl(s, b + 0x28), ==, (pre + 1) * 0x10);
        qtest_writel(s, b + 0x58, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0x120a0000);
    }
    /* Disabling an active recovery timer stops it without a timeout alarm. */
    qtest_writel(s, b, 5);
    qtest_writel(s, a + 0x18, UINT32_MAX);
    qtest_writel(s, b, 6);
    qtest_writel(s, b + 0x18, 0x31c);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 4) & 0xf0000, ==, 0);
    qtest_quit(s);
}

static void test_smu_recovery_clock(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = SMU_SAFE(1), a = SMU_GROUP(1, 10);

    smu_rt_setup(s, 1, 0xa01);
    smu_config(s, 1, 10, 18, 14);
    qtest_writel(s, 0xf0064200, (1u << 19) | 100);
    qtest_writel(s, 0xf0064400, 0x10002);
    qtest_writel(s, b, 6);
    qtest_clock_step(s, 50);
    qtest_writel(s, 0xf0064200, 100); /* Stop fSPB; fBACK keeps counting */
    qtest_clock_step(s, 300);
    g_assert_cmphex(qtest_readl(s, b + 4) & 0x10000, ==, 0);
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0);
    qtest_writel(s, 0xf0064200, (1u << 19) | 100);
    g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0x40001);
    g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0x120a0000);
    g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x10);
    qtest_quit(s);
}

static void test_wtu_access(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    /* Inspect WTU state after errors without SMM resetting the tested block. */
    qtest_writel(s, 0xf0060114, 0);
    g_assert_cmphex(qtest_readl(s, 0xf0000008), ==, 0x00edc001);
    qtest_writel(s, 0xf0000008, 0);
    g_assert_cmphex(qtest_readl(s, 0xf0000008), ==, 0x00edc001);
    for (unsigned n = 0; n < 8; n++) {
        uint64_t a = WTU_CTRLA(n);
        uint32_t initial = 0xfffc0000 | (n == 0 || n == 7 ? 0 : 1);

        g_assert_cmphex(qtest_readl(s, a), ==, 7);
        g_assert_cmphex(qtest_readl(s, a + 4), ==, initial);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, initial);
        /* Read-back password is intentionally unsuitable for writing. */
        qtest_writel(s, a, 6);
        g_assert_cmphex(qtest_readl(s, a), ==, 7);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, initial | 8);
        qtest_writel(s, a + 4, 0);
        qtest_writel(s, a + 8, 0); /* STAT is read-only */
        g_assert_cmphex(qtest_readl(s, a + 4), ==, initial);
        qtest_writel(s, a, 0xf8);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0xfffc000a);
        qtest_writel(s, a + 4, 0x12340021);
        /* Shadow writes do not change the running timeout mode. */
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0xfffc000a);
        qtest_writel(s, a, 0x2468); /* New password 0x1234 */
        qtest_writel(s, a, UINT32_MAX); /* Commit ignores PW and TCVI */
        g_assert_cmphex(qtest_readl(s, a), ==, 0x2497);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x12340021);
        qtest_writel(s, a, 0x2469); /* Successful check, no reload */
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x12340021);
    }
    qtest_clock_step(s, 1000000000);
    for (unsigned n = 0; n < 8; n++) {
        g_assert_cmphex(qtest_readl(s, WTU_CTRLA(n) + 8), ==, 0x12340021);
    }
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, WTU_CTRLA(5)), ==, 7);
    qtest_quit(s);
}

static void test_wtu_subword(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned n = 0; n < 8; n++) {
        uint64_t a = WTU_CTRLA(n);

        g_assert_cmphex(qtest_readb(s, a), ==, 7);
        /* Exact byte/halfword loads used by the customer Bootloader. */
        g_assert_cmphex(qtest_readb(s, a + 9), ==, 0);
        g_assert_cmphex(qtest_readw(s, a + 10), ==, 0xfffc);
        qtest_writeb(s, a, 0xf8);
        g_assert_cmphex(qtest_readb(s, a) & 1, ==, 0);
        qtest_writew(s, a + 6, 0x1234);
        qtest_writeb(s, a + 4, 0x21);
        qtest_writeb(s, a + 1, 0x24); /* Partial shadow password update */
        qtest_writeb(s, a, 1);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x12340021);
        g_assert_cmphex(qtest_readw(s, a), ==, 0x2407);
        qtest_writeb(s, a + 9, 0xff); /* Status writes remain ignored */
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x12340021);
        qtest_writeb(s, a, 0xf8); /* Retain the actual high password byte */
        g_assert_cmphex(qtest_readb(s, a) & 1, ==, 0);
        qtest_writeb(s, a + 5, 1); /* Enable time checking */
        qtest_writeb(s, a, 1);
        g_assert_cmphex(qtest_readb(s, a + 9), ==, 1);
        g_assert_cmphex(qtest_readw(s, a + 10), ==, 0x1234);
    }
    qtest_quit(s);
}

static void test_wtu_password_window(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t a = WTU_CTRLA(2);
    static const uint16_t sequence[] = { 1, 3, 7, 0xe, 0x1c, 0x38, 0x71 };

    qtest_writel(s, a, 0xf8);
    qtest_writel(s, a, 0); /* Seed the automatic password sequence with zero */
    qtest_writel(s, a + 4, 0x12340081);
    qtest_writel(s, a, 1);
    for (unsigned i = 0; i < G_N_ELEMENTS(sequence); i++) {
        qtest_writel(s, a, ((uint32_t)sequence[i] << 1) | 1);
        g_assert_cmphex(qtest_readl(s, a), ==,
                        (((uint32_t)sequence[i] << 1) | 1) ^ 0xfe);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x12340081);
    }
    qtest_writel(s, a, 0xe3); /* Reusing current PW is invalid in auto mode */
    g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x12340089);
    qtest_writel(s, a, 0x1c6); /* Next PW = 0xe3, unlock */
    g_assert_cmphex(qtest_readl(s, a) & 1, ==, 0);
    qtest_writel(s, a + 4, 0x00640701); /* Disabled, TC=1, tolerance=3 */
    qtest_writel(s, a, 1);
    for (unsigned estimate = 96; estimate <= 104; estimate++) {
        qtest_writel(s, a, ((~estimate & 0xffff) << 16) | 0x1c7);
        if (estimate == 96 || estimate == 104) {
            g_assert_cmphex(qtest_readl(s, a + 8) & 8, ==, 8);
            /* Clear the sticky error through a valid service sequence. */
            qtest_writel(s, a, (0xff9bu << 16) | 0x1c6);
            qtest_writel(s, a, 1);
        } else {
            g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x00640701);
        }
    }
    /* Saturating windows at 0 and 0xffff must not wrap to the other end. */
    for (unsigned edge = 0; edge < 2; edge++) {
        qtest_writel(s, a, (0xff9bu << 16) | 0x1c6);
        qtest_writel(s, a + 4, (edge ? 0xffff0000u : 0) | 0x701);
        qtest_writel(s, a, 1);
        qtest_writel(s, a, (edge ? 0 : 0xffff0000u) | 0x1c7);
        g_assert_cmphex(qtest_readl(s, a + 8) & 8, ==, 0);
        qtest_writel(s, a, (edge ? 0xffff0000u : 0) | 0x1c7);
        g_assert_cmphex(qtest_readl(s, a + 8) & 8, ==, 8);
        qtest_writel(s, a, (edge ? 0 : 0xffff0000u) | 0x1c6);
        qtest_writel(s, a + 4, 0x00640701);
        qtest_writel(s, a, 1);
    }
    qtest_quit(s);
}

static void test_wtu_timers(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    static const uint32_t tick_ns[] = { 327680, 5120, 1280 };

    qtest_writel(s, 0xf0060114, 0); /* Observe WTU expiry without SMM reset. */
    /* fSPB reset is 50 MHz, with /16384, /256 and /64 watchdog dividers. */
    for (unsigned rate = 0; rate < 3; rate++) {
        uint64_t a = WTU_CTRLA(rate + 1);
        uint32_t cfg = 0xfffe0000 | (rate << 4);

        wtu_config(s, rate + 1, cfg);
        qtest_clock_step(s, tick_ns[rate] - 1);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, cfg);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, cfg | 0x10000);
        qtest_writel(s, a, 0xf9); /* Check must not postpone overflow */
        qtest_clock_step(s, tick_ns[rate]);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, cfg | 4);
        /* Unlock enters a four-tick timeout using the old active divider. */
        qtest_writel(s, a, 0xf8);
        qtest_writel(s, a + 4, 0x12340001); /* Shadow configuration */
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0xfffc0006 | (rate << 4));
        qtest_clock_step(s, 4 * tick_ns[rate]);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x12340006 | (rate << 4));
        qtest_writel(s, a, 1);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x12340001);
    }
    qtest_quit(s);
}

static void test_wtu_alarm_restriction(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t a = WTU_CTRLA(4);

    wtu_config(s, 0, 0xfffc0001);
    wtu_config(s, 7, 0xfffc0001);
    qtest_irq_intercept_out_named(s, "/machine/soc/wtu", "alarm");
    wtu_config(s, 4, 0xfffe0060); /* Enable UR */
    qtest_writel(s, a, 0xf8);
    g_assert_cmphex(qtest_readl(s, a) & 1, ==, 1); /* SMU not in RUN */
    g_assert_cmphex(qtest_readl(s, a + 8) & 8, ==, 0);
    qtest_set_irq_in(s, "/machine/soc/wtu", "smu-run", 0, 1);
    qtest_writel(s, a, 0xf8);
    g_assert_cmphex(qtest_readl(s, a) & 1, ==, 0);
    qtest_writel(s, a, 1);
    qtest_clock_step(s, 2560);
    g_assert_true(qtest_get_irq(s, 4));
    g_assert_true(qtest_get_irq(s, 8));
    wtu_config(s, 4, 0xfffc0001);
    g_assert_false(qtest_get_irq(s, 4));
    g_assert_false(qtest_get_irq(s, 8));
    qtest_writel(s, WTU_CTRLA(6), 0); /* SEC is excluded from the aggregate */
    g_assert_true(qtest_get_irq(s, 6));
    g_assert_false(qtest_get_irq(s, 8));
    qtest_writel(s, WTU_CTRLA(7), 0);
    g_assert_true(qtest_get_irq(s, 7));
    g_assert_true(qtest_get_irq(s, 8));
    qtest_quit(s);
}

static void test_wtu_clock_wakeup(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t a = WTU_CTRLA(3);
    const uint32_t power = 1u << 19;

    qtest_writel(s, 0xf0060114, 0); /* Observe WTU expiry without SMM reset. */
    qtest_irq_intercept_out_named(s, "/machine/soc/wtu", "wakeup");
    wtu_config(s, 3, 0x7fff0020);
    g_assert_false(qtest_get_irq(s, 3));
    for (unsigned ns = 1; ns <= 1279; ns++) {
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x7fff0020);
    }
    qtest_clock_step(s, 1);
    g_assert_true(qtest_get_irq(s, 3));
    qtest_clock_step(s, 1280 * 32768);
    g_assert_false(qtest_get_irq(s, 3));
    g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x7fff0024);
    wtu_config(s, 3, 0x10000020);
    qtest_clock_step(s, 640); /* Preserve half of the /64 prescaler period */
    qtest_writel(s, 0xF0064200, power | 400);
    qtest_writel(s, 0xF0064400, 0x10002);
    qtest_writel(s, 0xF0064200, power | (1u << 16) | 400); /* SPB 200 MHz */
    qtest_clock_step(s, 159);
    g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x10000020);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x10010020);
    qtest_writel(s, 0xF0064200, 400); /* Stop */
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x10010020);
    qtest_writel(s, 0xF0064200, power | 400); /* Resume SPB 50 MHz */
    qtest_clock_step(s, 1280);
    g_assert_cmphex(qtest_readl(s, a + 8), ==, 0x10020020);
    qtest_quit(s);
}

static void test_stm_divider(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t sysccu = 0xF0064410;
    uint32_t value = qtest_readl(s, sysccu);
    uint32_t start[6];

    /* Reset source is 100 MHz. STMDIV=2 must produce 50 ticks/us. */
    qtest_writel(s, sysccu, (value & ~0x1F000000U) | (2U << 24));
    for (unsigned core = 0; core < 6; core++) {
        start[core] = qtest_readl(s, CPU_BASE(core) + 0x20);
    }
    qtest_clock_step(s, 1000);
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmpuint(qtest_readl(s, CPU_BASE(core) + 0x20) - start[core],
                         ==, 50);
    }
    /* Frequent reads must preserve elapsed time shorter than one tick. */
    uint32_t before_poll = qtest_readl(s, CPU_BASE(0) + 0x20);
    for (unsigned ns = 0; ns < 100; ns++) {
        qtest_clock_step(s, 1);
        qtest_readl(s, CPU_BASE(0) + 0x20);
    }
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20) - before_poll, ==, 5);
    /* Clock gating must freeze the counter rather than divide by zero. */
    qtest_writel(s, sysccu, value & ~0x1F000000U);
    uint32_t stopped = qtest_readl(s, CPU_BASE(3) + 0x20);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(3) + 0x20), ==, stopped);
    qtest_system_reset(s);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(3) + 0x20), ==, 0);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(3) + 0x20), ==, 50);
    qtest_quit(s);
}

static void test_stm_compare(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = CPU_BASE(3);
    const uint64_t sr0 = 0xF4432000 + (8 + 3 * 16 + 2) * 4;
    const uint64_t sr1 = sr0 + 4;
    const uint32_t config = (1U << 23) | (3U << 12) | 61;

    g_assert_cmphex(qtest_readl(s, base + 0x134), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x12c), ==, 0);
    /* Inactive VM banks and the removed TC3 ID register do not alias VM1. */
    qtest_writel(s, base + 0x100, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, base + 0x100), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 8), ==, 0);
    qtest_writel(s, sr0, config);
    qtest_writel(s, sr1, config + 1);
    qtest_writel(s, base + 0x128, 0x000f000f);
    qtest_writel(s, base + 0x120, 50);
    qtest_writel(s, base + 0x124, 75);
    qtest_writel(s, base + 0x12c, 0x31);
    qtest_writel(s, base + 0x130, 5);
    g_assert_cmphex(qtest_readl(s, base + 0x134), ==, 0);
    qtest_writel(s, base + 0x130, 15); /* Software set wins, no IRQ. */
    g_assert_cmphex(qtest_readl(s, base + 0x130), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x134), ==, 3);
    qtest_writel(s, base + 0x134, 0); /* ISR is read-only. */
    g_assert_cmphex(qtest_readl(s, base + 0x134), ==, 3);
    g_assert_cmphex(qtest_readl(s, sr0) & (1U << 24), ==, 0);
    g_assert_cmphex(qtest_readl(s, sr1) & (1U << 24), ==, 0);
    qtest_clock_step(s, 999);
    g_assert_cmphex(qtest_readl(s, sr0) & (1U << 24), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, sr0) & (1U << 24), ==, 1U << 24);
    g_assert_cmphex(qtest_readl(s, sr1) & (1U << 24), ==, 0);
    qtest_writel(s, sr0, config | (1U << 25));
    qtest_clock_step(s, 500);
    g_assert_cmphex(qtest_readl(s, sr1) & (1U << 24), ==, 1U << 24);
    g_assert_cmphex(qtest_readl(s, base + 0x12c), ==, 0x31);
    qtest_writel(s, sr1, (config + 1) | (1U << 25));
    /* Sticky ISR flags must not suppress repeated matches. */
    qtest_clock_step(s, 65536 * 20);
    g_assert_cmphex(qtest_readl(s, sr0) & (1U << 24), ==, 1U << 24);
    g_assert_cmphex(qtest_readl(s, sr1) & (1U << 24), ==, 1U << 24);
    qtest_writel(s, sr0, config | (1U << 25));
    qtest_writel(s, sr1, (config + 1) | (1U << 25));
    qtest_writel(s, base + 0x120, 85);
    qtest_writel(s, base + 0x12c, 3); /* CMP0 output changes to IR1. */
    qtest_clock_step(s, 200);
    g_assert_cmphex(qtest_readl(s, sr0) & (1U << 24), ==, 0);
    g_assert_cmphex(qtest_readl(s, sr1) & (1U << 24), ==, 1U << 24);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(4) + 0x12c), ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base + 0x134), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x12c), ==, 0);
    g_assert_cmphex(qtest_readl(s, sr1), ==, 0);
    qtest_quit(s);
}

static void test_stm_counter_gating(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = CPU_BASE(4);

    qtest_writeq(s, base + 0x20, 0xfffffffeULL);
    qtest_clock_step(s, 60);
    g_assert_cmphex(qtest_readq(s, base + 0x20), ==, 0x100000001ULL);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 1);
    g_assert_cmphex(qtest_readq(s, base + 0x138), ==, 0x100000001ULL);
    qtest_writeq(s, base + 0x138, UINT64_MAX - 1);
    qtest_clock_step(s, 60);
    g_assert_cmphex(qtest_readq(s, base + 0x20), ==, 1);
    qtest_writel(s, base + 0x120, 42);
    qtest_writel(s, base, 1);
    g_assert_cmphex(qtest_readl(s, base), ==, 3);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readq(s, base + 0x20), ==, 0);
    qtest_writel(s, base + 0x120, 99); /* Disabled register accesses ignored. */
    qtest_writeq(s, base + 0x20, 123);
    qtest_writel(s, base, 0);
    g_assert_cmphex(qtest_readq(s, base + 0x20), ==, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 42);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readq(s, base + 0x20), ==, 2);
    qtest_quit(s);
}

static void test_stm_shifted_compare(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = CPU_BASE(5);
    const uint64_t src = 0xF4432000 + (8 + 5 * 16 + 2) * 4;
    const uint32_t config = (1U << 23) | 60;

    qtest_writel(s, src, config);
    qtest_writel(s, base + 0x128, 0x8403); /* Relative == absolute, 4 bits << 4. */
    qtest_writel(s, base + 0x120, 0xfffffff2);
    qtest_writel(s, base + 0x130, 1);
    qtest_writel(s, base + 0x12c, 1);
    qtest_clock_step(s, 639);
    g_assert_cmphex(qtest_readl(s, base + 0x134) & 1, ==, 0);
    /* Reprogramming at a fractional tick must not delay the compare. */
    qtest_writel(s, base + 0x120, 2);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x134) & 1, ==, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    qtest_writel(s, src, config | (1U << 25));
    qtest_writel(s, base + 0x130, 1);
    qtest_clock_step(s, 5119);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    /* A 63-bit match period must not overflow into an immediate timer loop. */
    qtest_writel(s, base + 0x128, 0x1f1f);
    qtest_writel(s, base + 0x120, 0xffffffff);
    qtest_writel(s, src, config | (1U << 25));
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_quit(s);
}

static void test_hex_boot(void)
{
    g_autofree char *path = NULL;
    int fd = g_file_open_tmp("tc4z-XXXXXX.hex", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    g_assert_true(g_file_set_contents(path,
        ":02000004A00159\n:0400000078563412E8\n:00000001FF\n", -1, NULL));
    g_autofree char *quoted = g_shell_quote(path);
    g_autofree char *args = g_strdup_printf("-machine tc4z -kernel %s", quoted);
    QTestState *s = qtest_init(args);
    g_assert_cmphex(qtest_readl(s, 0x80010000), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xA0010000);
    qtest_writel(s, 0xA0010000, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x80010000), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xA0010000);
    qtest_quit(s);
    g_unlink(path);
}

static void test_tc4dx_compatibility(void)
{
    g_autofree char *cp_path = NULL;
    g_autofree char *kernel_path = NULL;
    int cp_fd = g_file_open_tmp("tc4dx-cp-XXXXXX.hex", &cp_path, NULL);
    int kernel_fd = g_file_open_tmp("tc4dx-rtos-XXXXXX.hex", &kernel_path,
                                    NULL);
    g_assert_cmpint(cp_fd, >=, 0);
    g_assert_cmpint(kernel_fd, >=, 0);
    close(cp_fd);
    close(kernel_fd);
    g_assert_true(g_file_set_contents(cp_path,
        ":02000004800278\n:0400000078563412E8\n:00000001FF\n", -1, NULL));
    g_assert_true(g_file_set_contents(kernel_path,
        ":02000004800377\n:04000000EFCDAB890C\n:00000001FF\n", -1, NULL));

    g_autofree char *quoted_cp = g_shell_quote(cp_path);
    g_autofree char *quoted_kernel = g_shell_quote(kernel_path);
    g_autofree char *args = g_strdup_printf(
        "-machine tc4dx,cp=%s,cp-entry=0xA0020000 -kernel %s "
        "-global tc4z-soc.watchdog-boot-firmware=off",
        quoted_cp, quoted_kernel);
    QTestState *s = qtest_init(args);

    /* Both images load, while cp-entry remains authoritative for CPU0. */
    g_assert_cmphex(qtest_readl(s, 0x80020000), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, 0x80030000), ==, 0x89ABCDEF);
    g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xA0020000);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x80020000), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, 0x80030000), ==, 0x89ABCDEF);
    g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xA0020000);
    qtest_quit(s);
    g_unlink(cp_path);
    g_unlink(kernel_path);
}

static void tc4z_wait_migration(QTestState *s);

static void test_tc4x_dre_config(const void *opaque)
{
    const char *machine = opaque;
    QTestState *s = qtest_initf("-machine %s "
                                "-global tc4z-soc.watchdog-boot-firmware=off",
                                machine);
    const uint64_t base = 0xF9030000;
    g_autofree char *dir = g_dir_make_tmp("tc4z-dre-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *to;

    /* CLC reports clock disabled and DISS follows DISR. */
    g_assert_cmphex(qtest_readl(s, base), ==, 3);
    qtest_writel(s, base, 0);
    g_assert_cmphex(qtest_readl(s, base), ==, 0);
    qtest_writel(s, base, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, base), ==, 0xb);
    qtest_writel(s, base, 0);

    /* Configuration registers and routing-table entries store exact words. */
    qtest_writel(s, base + 0x18, 0x8a123456);
    qtest_writel(s, base + 0x1340, 0x00000003);
    qtest_writel(s, base + 0x1344, 0x12345678);
    qtest_writel(s, base + 0x1348, 0x00000800);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0x8a123456);
    g_assert_cmphex(qtest_readl(s, base + 0x1340), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x1344), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, base + 0x1348), ==, 0x800);

    /* CAD and embedded DRE RAM are byte-addressable; 64-bit RAM works. */
    qtest_writel(s, base + 0x8000, 0x00440000);
    g_assert_cmphex(qtest_readl(s, base + 0x8000), ==, 0x00440000);
    qtest_writeq(s, base + 0x9000, 0x0123456789abcdefULL);
    g_assert_cmphex(qtest_readq(s, base + 0x9000),
                    ==, 0x0123456789abcdefULL);

    /* The register and RAM window survives whole-machine migration. */
    to = qtest_initf("-machine %s -incoming defer "
                     "-global tc4z-soc.watchdog-boot-firmware=off",
                     machine);
    qtest_clock_set(to, qtest_clock_step(s, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }",
        uri);
    qtest_qmp_assert_success(s,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(s);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, base + 0x18), ==, 0x8a123456);
    g_assert_cmphex(qtest_readl(to, base + 0x1340), ==, 3);
    g_assert_cmphex(qtest_readl(to, base + 0x8000), ==, 0x00440000);
    g_assert_cmphex(qtest_readq(to, base + 0x9000),
                    ==, 0x0123456789abcdefULL);

    qtest_system_reset(to);
    g_assert_cmphex(qtest_readl(to, base), ==, 3);
    g_assert_cmphex(qtest_readl(to, base + 0x18), ==, 0);
    g_assert_cmphex(qtest_readl(to, base + 0x1340), ==, 0);
    g_assert_cmphex(qtest_readl(to, base + 0x8000), ==, 0);
    g_assert_cmphex(qtest_readq(to, base + 0x9000), ==, 0);

    qtest_quit(s);
    qtest_quit(to);
    g_rmdir(dir);
}

static void test_interrupt_routing(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t src = 0xF4432000ULL + 772 * 4;
    const uint64_t cpu3_vm1 = 0xF4430C00ULL + 3 * 0x34 + 4;
    const uint32_t config = (1U << 23) | (3U << 12) |
                            (1U << 11) | (1U << 8) | 73;

    /* CAN source numbers exceed 511. They must survive arbitration intact. */
    qtest_writel(s, src, config | (1U << 26));
    uint32_t winner = qtest_readl(s, cpu3_vm1);
    g_assert_cmphex(winner, ==, 0x80001000U | (1U << 27) | (772U << 16) | 73);
    g_assert_cmphex(qtest_readl(s, 0xF4430C04), ==, 0);
    g_assert_cmphex(qtest_readl(s, cpu3_vm1 - 4), ==, 0);
    qtest_writel(s, src, config | (1U << 25));
    g_assert_cmphex(qtest_readl(s, cpu3_vm1), ==, 0);
    qtest_writel(s, src, config | (1U << 26));
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, src), ==, 0);
    g_assert_cmphex(qtest_readl(s, cpu3_vm1), ==, 0);
    qtest_quit(s);
}

static void assert_cpu_irq_priority(QTestState *s, unsigned cpu,
                                    unsigned priority)
{
    g_autoptr(QDict) response = qtest_qmp(s,
        "{'execute': 'human-monitor-command', 'arguments': {"
        "'command-line': 'info registers', 'cpu-index': %u}}", cpu);
    const char *icr = strstr(qdict_get_str(response, "return"), "ICR:");

    g_assert_nonnull(icr);
    g_assert_cmpuint((g_ascii_strtoull(icr + 4, NULL, 16) >> 16) & 255,
                     ==, priority);
}

static void test_interrupt_arbitration(const void *opaque)
{
    const char *machine = opaque;
    QTestState *s = qtest_initf("-machine %s", machine);
    const uint64_t ir_base = !strcmp(machine, "tc49") ? 0xf0030000 :
                                                      0xf4430000;
    const uint64_t src_base = ir_base + 0x2000;
    const uint64_t winner3 = ir_base + 0xc00 + 3 * 0x34;
    const uint64_t winner4 = ir_base + 0xc00 + 4 * 0x34 + 3 * 4;
    const unsigned sources[] = { 63, 64, 511, 512, 1023, 1024, 1999 };
    const uint32_t config = (1U << 23) | (3U << 12) | 61;

    /* Equal priorities across sparse SRC ranges: the lowest source wins,
     * independent of the order in which requests were raised. */
    for (unsigned i = ARRAY_SIZE(sources); i--;) {
        qtest_writel(s, src_base + sources[i] * 4, config | (1U << 26));
        g_assert_cmphex(qtest_readl(s, winner3), ==,
                        0x80001000U | (sources[i] << 16) | 61);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(sources); i++) {
        qtest_writeb(s, src_base + sources[i] * 4 + 3, 2);
        g_assert_cmphex(qtest_readl(s, winner3), ==,
                        i + 1 == ARRAY_SIZE(sources) ? 0 :
                        0x80001000U | (sources[i + 1] << 16) | 61);
    }

    /* A disabled request stays pending; enabling it changes the winner.
     * Changing priority while the IRQ remains high must update the CPU. */
    qtest_writel(s, src_base + 64 * 4, config | (1U << 26));
    qtest_writel(s, src_base + 63 * 4, (3U << 12) | 90 | (1U << 26));
    g_assert_cmphex(qtest_readl(s, winner3), ==, 0x8040103d);
    qtest_writeb(s, src_base + 63 * 4 + 2, 0x80);
    g_assert_cmphex(qtest_readl(s, winner3), ==, 0x803f105a);
    assert_cpu_irq_priority(s, 3, 90);
    qtest_writeb(s, src_base + 63 * 4, 50);
    g_assert_cmphex(qtest_readl(s, winner3), ==, 0x8040103d);
    assert_cpu_irq_priority(s, 3, 61);

    /* Retarget a pending request, including VM and CS, without SETR. */
    qtest_writel(s, src_base + 64 * 4,
                (1U << 23) | (4U << 12) | (1U << 11) | (3U << 8) | 61);
    g_assert_cmphex(qtest_readl(s, winner4), ==, 0x8840103d);
    g_assert_cmphex(qtest_readl(s, winner4 - 12), ==, 0);
    g_assert_cmphex(qtest_readl(s, winner3), ==, 0x803f1032);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, winner3), ==, 0);
    g_assert_cmphex(qtest_readl(s, winner4), ==, 0);
    qtest_writel(s, src_base + 1024 * 4, config | (1U << 26));
    g_assert_cmphex(qtest_readl(s, winner3), ==, 0x8400103d);
    qtest_quit(s);
}

static void test_interrupt_partial_access(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t src = 0xF4433420;
    const uint64_t winner = 0xF4430C00 + 2 * 0x34 + 4;
    const uint32_t config = (1U << 23) | (2U << 12) | (1U << 8) | 73;

    qtest_writel(s, src, config);
    for (unsigned byte = 0; byte < 4; byte++) {
        g_assert_cmphex(qtest_readb(s, src + byte), ==,
                        (config >> (byte * 8)) & 0xff);
    }
    g_assert_cmphex(qtest_readw(s, src), ==, config & 0xffff);
    g_assert_cmphex(qtest_readw(s, src + 2), ==, config >> 16);
    qtest_writeb(s, src + 3, 4); /* SETR without rewriting configuration. */
    g_assert_cmphex(qtest_readl(s, src), ==, config | (1U << 24));
    g_assert_cmphex(qtest_readl(s, winner), ==, 0x85081049);
    qtest_writeb(s, src, 74); /* Priority-only write retains pending/enable. */
    g_assert_cmphex(qtest_readl(s, src), ==, (config + 1) | (1U << 24));
    g_assert_cmphex(qtest_readl(s, winner) & 0xff, ==, 74);
    qtest_writeb(s, src + 3, 2); /* CLRR */
    g_assert_cmphex(qtest_readl(s, src), ==, config + 1);
    g_assert_cmphex(qtest_readl(s, winner), ==, 0);
    qtest_writeb(s, src + 3, 1); /* SRR is read-only. */
    g_assert_cmphex(qtest_readl(s, src), ==, config + 1);
    qtest_writeb(s, src + 2, 0); /* Clear only SRE. */
    g_assert_cmphex(qtest_readl(s, src), ==, (config + 1) & ~(1U << 23));
    qtest_writew(s, src + 2, 0x480); /* Enable + SETR in upper halfword. */
    g_assert_cmphex(qtest_readl(s, src), ==, (config + 1) | (1U << 24));
    g_assert_cmphex(qtest_readl(s, winner) & 0xff, ==, 74);
    qtest_quit(s);
}

static void test_interrupt_retrigger(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t src = 0xF4432000ULL + 63 * 4;
    const uint64_t winner = 0xF4430C00ULL + 3 * 0x34 + 4;
    const uint32_t config = (1U << 23) | (3U << 12) | (1U << 8) | 61;

    /* Exercise the named SRC input rather than writing SETR directly. */
    qtest_writel(s, src, config);
    qtest_set_irq_in(s, "/machine/soc/ir", "irq", 63, 1);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    g_assert_cmphex(qtest_readl(s, winner), ==,
                    0x80001000U | (63U << 16) | 61);

    /* A falling level does not consume the latched request. */
    qtest_set_irq_in(s, "/machine/soc/ir", "irq", 63, 0);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);

    /* A second rising edge while pending sets overflow. */
    qtest_set_irq_in(s, "/machine/soc/ir", "irq", 63, 1);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 27), ==, 1U << 27);
    qtest_set_irq_in(s, "/machine/soc/ir", "irq", 63, 0);

    /* Software clear removes SRR but preserves overflow until IOVCLR. */
    qtest_writel(s, src, config | (1U << 25));
    g_assert_cmphex(qtest_readl(s, src), ==, config | (1U << 27));
    g_assert_cmphex(qtest_readl(s, winner), ==, 0);
    qtest_writel(s, src, config | (1U << 28));
    g_assert_cmphex(qtest_readl(s, src), ==, config);

    /* The next real active edge must create a fresh service request. */
    qtest_set_irq_in(s, "/machine/soc/ir", "irq", 63, 1);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, src), ==, config | (1U << 24));
    g_assert_cmphex(qtest_readl(s, winner), ==,
                    0x80001000U | (63U << 16) | 61);
    qtest_quit(s);
}

static void test_interrupt_source_matrix(const void *opaque)
{
    const char *machine = opaque;
    QTestState *s = qtest_initf("-machine %s", machine);
    const uint64_t ir_base = !strcmp(machine, "tc49") ? 0xf0030000 :
                                                      0xf4430000;
    const uint64_t src_base = ir_base + 0x2000;
    const uint32_t srr = 1U << 24;

    /*
     * Verify every implemented source register independently. Set and clear
     * one request at a time so the matrix does not accumulate interrupts.
     * Cpu/TOS/VM fields still cycle across their full range. Delivery,
     * priority arbitration and lost-wakeup behavior use the focused tests.
     */
    for (unsigned source = 0; source < 2000; source++) {
        const uint64_t reg = src_base + source * 4;
        const uint32_t config = (1U << 23) |
                                ((source % 8) << 8) |
                                (((source / 6) % 6) << 12) |
                                (((source / 8) & 1) << 11) |
                                ((source % 255) + 1);
        uint32_t value;

        qtest_writel(s, reg, config);
        value = qtest_readl(s, reg);
        g_assert_cmphex(value, ==, config);

        qtest_writeb(s, reg + 3, 4); /* SETR */
        value = qtest_readl(s, reg);
        g_assert_cmphex(value, ==, config | srr);

        qtest_writeb(s, reg + 3, 2); /* CLRR */
        value = qtest_readl(s, reg);
        g_assert_cmphex(value, ==, config);
    }

    qtest_system_reset(s);
    for (unsigned source = 0; source < 2000; source += 1999) {
        g_assert_cmphex(qtest_readl(s, src_base + source * 4), ==, 0);
    }
    qtest_quit(s);
}

static void test_lmu_regions(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned bank = 0; bank < 6; bank++) {
        uint64_t base = 0xFB000000ULL + bank * 0x10000;
        for (unsigned region = 0; region < 16; region++) {
            qtest_writel(s, base + 0x70, region << 8);
            qtest_writel(s, base + 0x300, 0x1000 | bank << 8 | region);
        }
        for (unsigned region = 0; region < 16; region++) {
            uint32_t expected = 0x1000 | bank << 8 | region;
            qtest_writel(s, base + 0x70, region << 8);
            g_assert_cmphex(qtest_readl(s, base + 0x300), ==, expected);
            qtest_writel(s, base + 0x80 + region * 0x20, 0);
            g_assert_cmphex(qtest_readl(s, base + 0x80 + region * 0x20),
                            ==, expected);
        }
    }
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0xFB050070), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xFB050080), ==, 0x10000003);
    qtest_quit(s);
}

static void test_hsphy_control(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF2000000;

    /* Driver enable/disable sequence, including read-only DISS. */
    qtest_writel(s, base, 2);
    g_assert_cmphex(qtest_readl(s, base), ==, 0);
    qtest_writel(s, base, 9);
    g_assert_cmphex(qtest_readl(s, base), ==, 11);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x24, 0x8100000d);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0x01000005);
    qtest_writel(s, base + 0x24, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0x01000005);

    qtest_writel(s, base + 0x200, 0x1f);
    qtest_writel(s, base + 0xc, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x200), ==, 0x1f);
    qtest_writel(s, base + 0x10, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x200), ==, 0);
    qtest_writel(s, base + 0x14, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 1);
    qtest_writel(s, base + 0x10, 1U << 31);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0xc), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x10), ==, 0);
    qtest_writel(s, base + 0x40, 0x12345678);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x40), ==, 0);
    qtest_quit(s);
}

static uint32_t hsphy_phy_read(QTestState *s, unsigned port, unsigned addr)
{
    uint64_t ctrl = 0xF2000230ULL + port * 8;

    qtest_writel(s, ctrl, 0xa0000 | addr);
    g_assert_cmphex(qtest_readl(s, ctrl) & 0x80000, ==, 0x80000);
    qtest_clock_step(s, 1279);
    g_assert_cmphex(qtest_readl(s, ctrl) & 0x80000, ==, 0x80000);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, ctrl) & 0x80000, ==, 0);
    return qtest_readl(s, ctrl + 4);
}

static void test_hsphy_boot_phyreg(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t base = 0xF2000000;

    /* INITDONE is read-only and cannot advance with the module disabled. */
    qtest_writel(s, base + 0x214, 8);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, base + 0x214), ==, 0);
    qtest_writel(s, base, 0);
    qtest_clock_step(s, 39999);
    g_assert_cmphex(qtest_readl(s, base + 0x214), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x214), ==, 8);
    g_assert_cmphex(qtest_readl(s, base + 0x21c), ==, 8);
    g_assert_cmphex(hsphy_phy_read(s, 0, 0x4050), ==, 0);

    /* Calibration needs external-load completion, independently per PHY. */
    qtest_writel(s, base + 0x214, 16);
    qtest_clock_step(s, 50000);
    qtest_writel(s, base, 1);
    qtest_clock_step(s, 1000000);
    qtest_writel(s, base, 0);
    g_assert_cmphex(hsphy_phy_read(s, 0, 0x4050), ==, 0);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(hsphy_phy_read(s, 0, 0x4050), ==, 2);
    g_assert_cmphex(hsphy_phy_read(s, 1, 0x4050), ==, 0);

    /* A busy indirect transaction keeps its address and 16-bit payload. */
    qtest_writel(s, base + 0x234, 0x1234abcd);
    qtest_writel(s, base + 0x230, 0xc1234);
    qtest_writel(s, base + 0x234, 0);
    qtest_writel(s, base + 0x230, 0xc1236);
    qtest_clock_step(s, 1280);
    g_assert_cmphex(hsphy_phy_read(s, 0, 0x1234), ==, 0xabcd);
    g_assert_cmphex(hsphy_phy_read(s, 0, 0x1236), ==, 0);
    g_assert_cmphex(hsphy_phy_read(s, 1, 0x1234), ==, 0);

    /* Reset cancels an access and restarts boot after reset release. */
    qtest_writel(s, base + 0x230, 0xa1234);
    qtest_writel(s, base + 0x214, 0x80);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, base + 0x214), ==, 0x80);
    g_assert_cmphex(qtest_readl(s, base + 0x230) & 0x80000, ==, 0);
    qtest_writel(s, base + 0x214, 0);
    qtest_clock_step(s, 40000);
    g_assert_cmphex(qtest_readl(s, base + 0x214), ==, 8);
    g_assert_cmphex(hsphy_phy_read(s, 0, 0x4050), ==, 0);

    /* Unsupported boot-bypass mode cannot fabricate a ready PHY. */
    qtest_writel(s, base + 0x214, 0x40);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, base + 0x214), ==, 0x40);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x214), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x230), ==, 0);
    qtest_quit(s);
}

static void test_hsphy_xpcs(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t tx = 0xF28600c8;
    const uint64_t tx_sts = 0xF2860100;
    const uint64_t rx = 0xF2860148;
    const uint64_t rx_sts = 0xF2860180;
    const uint64_t pcs = 0xF28C0000;
    const uint64_t dig = 0xF28E0000;
    const uint64_t power = 0xF28E0040;

    /* Only implemented writable fields survive; ports are independent. */
    qtest_writel(s, tx, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, tx), ==, 0x311);
    g_assert_cmphex(qtest_readl(s, tx + 0x800000), ==, 0);
    qtest_writel(s, tx_sts, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, tx_sts), ==, 0);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, tx) & 1, ==, 1);
    qtest_writel(s, 0xF2000000, 0);
    /* The iLLD uses XPCS SRAM; MCAL uses PHY0_CTRL1 for these same pins. */
    qtest_writel(s, 0xF286026c, 2);
    g_assert_cmphex(qtest_readl(s, 0xF2000214), ==, 16);
    qtest_clock_step(s, 40000);
    g_assert_cmphex(qtest_readl(s, 0xF286026c), ==, 3);
    qtest_clock_step(s, 100000);

    /* Each edge requires a reference-clock interval, after calibration. */
    qtest_clock_step(s, 3999);
    g_assert_cmphex(qtest_readl(s, tx) & 1, ==, 1);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, tx) & 1, ==, 0);
    g_assert_cmphex(qtest_readl(s, tx_sts), ==, 1);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, tx_sts), ==, 0);

    /* Clock gating holds the request; enabling resumes both directions. */
    qtest_writel(s, 0xF2000000, 1);
    qtest_writel(s, tx, 1);
    qtest_writel(s, rx, 1);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, tx), ==, 1);
    g_assert_cmphex(qtest_readl(s, rx), ==, 1);
    qtest_writel(s, 0xF2000000, 0);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, tx_sts), ==, 1);
    g_assert_cmphex(qtest_readl(s, rx_sts), ==, 1);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, tx_sts) | qtest_readl(s, rx_sts), ==, 0);

    qtest_writel(s, 0xF28601c0, 1);
    qtest_writel(s, dig, 0x100);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, dig) & 0x100, ==, 0);
    g_assert_cmphex(qtest_readl(s, power), ==, 4 << 2);
    qtest_writel(s, pcs, 0x800);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, power), ==, 6 << 2);
    qtest_writel(s, power, 0);
    g_assert_cmphex(qtest_readl(s, power), ==, 6 << 2);
    qtest_writel(s, pcs, 0);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, power), ==, 4 << 2);
    /* Power-good is not link-up and cannot complete auto-negotiation. */
    g_assert_cmphex(qtest_readl(s, pcs + 4) & 4, ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xF2FC0004) & 0x24, ==, 0);
    qtest_writel(s, dig, 0x8000);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, dig), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xF28601c0), ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, tx), ==, 0);
    qtest_quit(s);
}

static void test_smm_software_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF0060000;

    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 4);
    /* The production startup routine uses LD.BU for reset classification. */
    g_assert_cmphex(qtest_readb(s, base + 0x108), ==, 4);
    g_assert_cmphex(qtest_readb(s, base + 0x109), ==, 0);
    qtest_writel(s, base + 0x128, 0x11223344);
    qtest_writeb(s, base + 0x129, 0xaa);
    qtest_writew(s, base + 0x12a, 0xbbcc);
    g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 0xbbccaa44);
    qtest_writel(s, base + 0x104, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 4);
    qtest_writel(s, base + 0x128, 0x12345678);
    qtest_writel(s, base + 0xc0, 2); /* SW=0 disables the reset trigger. */
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 0x12345678);
    /* Keep SMM runtime reset control configurable after PINIT_DONE. */
    qtest_writel(s, base + 0xc, 12);
    qtest_writel(s, base + 0xc, 9);
    qtest_writel(s, base + 0x154, UINT32_MAX);
    qtest_writel(s, base + 0x154, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x154), ==, 0x10000);
    qtest_writel(s, base + 0x110, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0);
    qtest_writel(s, 0xF2000000, 0);
    qtest_writel(s, CPU_PC(3), 0x80600000);
    qtest_writel(s, CPU_BOOTCON(3), 0);
    qtest_writel(s, base + 0x114, 1U << 24);
    qtest_writel(s, base + 0xc0, 2);
    qtest_qmp_eventwait(s, "RESET");
    g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0x50);
    g_assert_cmphex(qtest_readl(s, base + 0x108), ==, 0x10);
    g_assert_cmphex(qtest_readl(s, base + 0xfc), ==, 0x200);
    g_assert_cmphex(qtest_readl(s, base + 0x100), ==, 0x200);
    g_assert_cmphex(qtest_readl(s, base + 0x154), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0xc0), ==, 0);
    g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xA0010000);
    g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0xF2000000), ==, 3);
    qtest_writel(s, base + 0x110, 1);
    g_assert_cmphex(qtest_readl(s, base + 0xfc), ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 4);
    qtest_quit(s);
}

static void test_smm_application_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xf0060000, ramp = 0xf0064200;
    static const uint32_t accen[2][6] = {
        { 0x10000003, 0, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff },
        { 0x1000, 0, 0x1000, 0, 0x00ff00ff, 0x00ff00ff },
    };

    qtest_writel(s, ramp, (1u << 19) | (1u << 16) | 400);
    qtest_writel(s, 0xf0064400, 0x10002); /* STM at 200 MHz */
    qtest_writel(s, 0xf0064500, 0xcfff);
    qtest_writel(s, SMU_SAFE(0), 0); /* PowerOn-domain RUN state */
    qtest_writel(s, base + 0x128, 0x12345678);
    qtest_writel(s, base + 0x114, 2u << 24); /* Software Application Reset */
    qtest_writel(s, base + 0x110, 1);
    qtest_writel(s, 0xb0401000, 0xabcddcba);
    qtest_writel(s, 0xae000100, 0xdeadbeef);
    qtest_writel(s, 0xf2000000, 0);
    qtest_writel(s, 0xf00240f0, 0x200);
    qtest_writel(s, CPU_PC(3), 0x80600000);
    qtest_writel(s, CPU_BOOTCON(3), 0);
    for (unsigned bank = 0; bank < 2; bank++) {
        for (unsigned reg = 0; reg < 6; reg++) {
            uint64_t address = base + 0x18 + bank * 0x20 + reg * 4;
            MemTxAttrs owner = { .requester_id = bank ? 12 : 28 };
            uint32_t value = !bank && !reg ? 1u << 28 : 0;

            g_assert_cmphex(qtest_readl(s, address), ==, accen[bank][reg]);
            /* Keep the debug writer able to request the reset. CS APU
             * configuration belongs to TAG12, including in INIT state. */
            g_assert_cmphex(qtest_write_attrs(s, address, 4, owner, value),
                            ==, MEMTX_OK);
            g_assert_cmphex(qtest_readl(s, address), ==, value);
        }
    }
    qtest_writel(s, base + 0xc0, 2);
    qtest_qmp_eventwait(s, "RESET");
    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0x60);
    g_assert_cmphex(qtest_readl(s, base + 0x108), ==, 0x20);
    g_assert_cmphex(qtest_readl(s, base + 0xfc), ==, 0x200);
    g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, ramp), ==, (1u << 19) | 400);
    g_assert_cmphex(qtest_readl(s, 0xf0064400), ==, 0x10002);
    g_assert_cmphex(qtest_readl(s, 0xf0064500), ==, 0xcfff);
    g_assert_cmphex(qtest_readl(s, SMU_SAFE(0) + 0x20), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0xf002411c), ==, 0);
    g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xa0010000);
    g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0xf2000000), ==, 3);
    g_assert_cmphex(qtest_readl(s, 0xb0401000), ==, 0xabcddcba);
    g_assert_cmphex(qtest_readl(s, 0xae000100), ==, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(0) + 0x20), ==, 0);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20), ==, 200);
    for (unsigned bank = 0; bank < 2; bank++) {
        for (unsigned reg = 0; reg < 6; reg++) {
            g_assert_cmphex(qtest_readl(s, base + 0x18 + bank * 0x20 + reg * 4),
                            ==, accen[bank][reg]);
        }
    }
    /* System Reset clears CLOCK and outranks the older Application status. */
    qtest_writel(s, base + 0x114, 1u << 24);
    qtest_writel(s, base + 0xc0, 2);
    qtest_qmp_eventwait(s, "RESET");
    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0x70);
    g_assert_cmphex(qtest_readl(s, base + 0x108), ==, 0x10);
    g_assert_cmphex(qtest_readl(s, ramp), ==, 400);
    g_assert_cmphex(qtest_readl(s, 0xf0064400), ==, 0x10001);
    g_assert_cmphex(qtest_readl(s, 0xf0064500), ==, 0);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20), ==, 50);
    qtest_quit(s);
}

static void test_smm_stm_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t smm = 0xf0060000;

    for (unsigned core = 0; core < 6; core++) {
        for (unsigned kind = 1; kind <= 2; kind++) {
            for (unsigned cmp = 0; cmp < 2; cmp++) {
                uint64_t b = CPU_BASE(core);
                uint32_t trigger = 1u << (10 + core);

                qtest_system_reset(s);
                qtest_writel(s, smm + 0x110, 1);
                qtest_writel(s, b + 0x128, 0x001f001f);
                qtest_writel(s, b + 0x120, cmp ? 10000 : 5);
                qtest_writel(s, b + 0x124, cmp ? 5 : 10000);
                qtest_writel(s, b + 0x12c, 0); /* No interrupt enable needed. */
                qtest_writel(s, smm + 0x118, kind << (3 * core));
                qtest_writel(s, b + 0x130, 15); /* Software ISR set is no match. */
                qtest_writel(s, 0xb0401000, 0xdeadbeef);
                qtest_writel(s, CPU_PC(3), 0xa0012300);
                qtest_writel(s, CPU_BOOTCON(3), 0);
                qtest_clock_step(s, 99);
                g_assert_cmphex(qtest_readl(s, smm + 0x104), ==, 0);
                qtest_clock_step(s, 1);
                qtest_qmp_eventwait(s, "RESET");
                g_assert_cmphex(qtest_readl(s, smm + 0x104), ==,
                                kind == 1 ? 0x50 : 0x60);
                g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, trigger);
                g_assert_cmphex(qtest_readl(s, smm + 0x100), ==, trigger);
                g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xa0010000);
                g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 1);
                g_assert_cmphex(qtest_readl(s, 0xb0401000), ==, 0xdeadbeef);
                g_assert_cmpuint(qtest_readl(s, b + 0x20), ==, kind == 1 ? 0 : 5);
                if (kind == 2) {
                    /* Application Reset retains the STM. A second match
                     * must still reset, even though ISR is already sticky. */
                    g_assert_cmphex(qtest_readl(s, b + 0x128), ==, 0x001f001f);
                    qtest_writel(s, b + 0x120 + cmp * 4, 9);
                    qtest_writel(s, smm + 0x110, 1);
                    qtest_clock_step(s, 79);
                    g_assert_cmphex(qtest_readl(s, smm + 0x104), ==, 0);
                    qtest_clock_step(s, 1);
                    qtest_qmp_eventwait(s, "RESET");
                    g_assert_cmphex(qtest_readl(s, smm + 0x104), ==, 0x60);
                    g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, trigger);
                    g_assert_cmpuint(qtest_readl(s, b + 0x20), ==, 9);
                }
                qtest_writel(s, smm + 0x118, 0);
            }
        }
    }
    /* Concurrent sources retain both causes; System Reset takes precedence
     * regardless of which timer delivers its request first. */
    for (unsigned system_core = 0; system_core < 2; system_core++) {
        qtest_system_reset(s);
        qtest_writel(s, smm + 0x110, 1);
        for (unsigned core = 0; core < 2; core++) {
            qtest_writel(s, CPU_BASE(core) + 0x128, 0x001f001f);
            qtest_writel(s, CPU_BASE(core) + 0x120, 5);
            qtest_writel(s, CPU_BASE(core) + 0x124, 10000);
        }
        qtest_writel(s, smm + 0x118, system_core ? 2 | (1u << 3) : 1 | (2u << 3));
        qtest_clock_step(s, 100);
        qtest_qmp_eventwait(s, "RESET");
        g_assert_cmphex(qtest_readl(s, smm + 0x104), ==, 0x50);
        g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, 0xc00);
        g_assert_cmphex(qtest_readl(s, smm + 0x100), ==, 0xc00);
        qtest_writel(s, smm + 0x118, 0);
        g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20), ==, 0);
        g_assert_cmpuint(qtest_readl(s, CPU_BASE(1) + 0x20), ==, 0);
    }
    qtest_system_reset(s);
    for (unsigned kind = 0; kind <= 7; kind += 7) {
        qtest_writel(s, smm + 0x118, kind);
        qtest_set_irq_in(s, "/machine/soc/smm", "stm-reset", 0, 1);
        qtest_set_irq_in(s, "/machine/soc/smm", "stm-reset", 0, 0);
        qtest_clock_step(s, 100);
        g_assert_cmphex(qtest_readl(s, smm + 0x104), ==, 4);
        g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, 0);
    }
    qtest_quit(s);
}

static void test_smm_smu_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xf0060000;

    for (unsigned n = 0; n < 2; n++) {
        uint64_t b = SMU_SAFE(n), a = SMU_GROUP(n, 10);
        uint32_t control = 1u << (12 + 6 * n);
        uint32_t trigger = 1u << (5 + 2 * n);

        g_assert_cmphex(qtest_readl(s, base + 0x114), ==, 0x10402);
        smu_config(s, n, 10, 0, 14);
        qtest_writel(s, b + 0x1c, 0xbc);
        qtest_writel(s, b + 8, 0x403fff55);
        qtest_writel(s, b + 0x24, 0x00090003);
        qtest_writel(s, b + 0x1c, 0xffbc);
        qtest_writel(s, b, 0);
        qtest_writel(s, base + 0x128, 0x12345678);
        qtest_writel(s, base + 0x114, control);
        qtest_writel(s, base + 0x110, 1);
        qtest_writel(s, 0xb0401000, 0xabcddcba);
        qtest_writel(s, 0xf2000000, 0);
        qtest_writel(s, CPU_PC(3), 0x80600000);
        qtest_writel(s, CPU_BOOTCON(3), 0);
        qtest_writel(s, b, 6);
        qtest_qmp_eventwait(s, "RESET");
        g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0x50);
        g_assert_cmphex(qtest_readl(s, base + 0x108), ==, 0x10);
        g_assert_cmphex(qtest_readl(s, base + 0xfc), ==, trigger);
        g_assert_cmphex(qtest_readl(s, base + 0x100), ==, trigger);
        g_assert_cmphex(qtest_readl(s, base + 0x120 + 4 * n), ==, 0x2800);
        g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, base + 0x114), ==, control);
        g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0x000a0000);
        g_assert_cmphex(qtest_readl(s, b + 8), ==, 0x403fff55);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0x00090003);
        g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x10);
        g_assert_cmphex(qtest_readl(s, a + 0x1c), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x1c), ==, 0);
        g_assert_cmphex(qtest_readl(s, a + 0x18), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0);
        g_assert_cmphex(qtest_readl(s, CPU_PC(0)), ==, 0xa0010000);
        g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0xf2000000), ==, 3);
        g_assert_cmphex(qtest_readl(s, 0xb0401000), ==, 0xabcddcba);
        /* Retained RUN must still enforce the WTU unlock restriction. */
        wtu_config(s, 5, 0xfffc0041);
        qtest_writel(s, WTU_CTRLA(5), 0xf8);
        g_assert_cmphex(qtest_readl(s, WTU_CTRLA(5)) & 1, ==, 1);
        qtest_writel(s, base + 0x120 + 4 * n, 0); /* Read-only diagnostic */
        qtest_writel(s, base + 0x110, 1); /* CLRC does not clear SMU source */
        g_assert_cmphex(qtest_readl(s, base + 0xfc), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x120 + 4 * n), ==, 0x2800);
        qtest_writel(s, base + 0x110, 1u << 16);
        g_assert_cmphex(qtest_readl(s, base + 0x120 + 4 * n), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0x000a0000);
        qtest_system_reset(s);
        g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0);
        g_assert_cmphex(qtest_readl(s, a + 0x1c), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0);
    }
    qtest_quit(s);
}

static void smm_trigger_application(QTestState *s, unsigned unit, unsigned alarm)
{
    smu_config(s, unit, 10, alarm, 6);
    if (!(qtest_readl(s, SMU_SAFE(unit) + 0x20) & 1)) {
        qtest_writel(s, SMU_SAFE(unit), 0);
    }
    qtest_writel(s, SMU_SAFE(unit), (alarm << 4) | 6);
    qtest_qmp_eventwait(s, "RESET");
}

static void smm_check_permanent_cores(QTestState *s)
{
    for (unsigned core = 0; core < 6; core++) {
        uint32_t pc = qtest_readl(s, CPU_PC(core));

        qtest_writel(s, CPU_PC(core), 0xa0012300);
        qtest_writel(s, CPU_BOOTCON(core), 0);
        g_assert_cmphex(qtest_readl(s, CPU_PC(core)), ==, pc);
        g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(core)), ==, core != 0);
    }
}

static void test_smm_smu_application_reset(void)
{
    const uint64_t smm = 0xf0060000;
    const uint32_t dwr = 1u << 21;

    for (unsigned first = 0; first < 2; first++) {
        for (unsigned clear = 0; clear < 4; clear++) {
            QTestState *s = qtest_init("-machine tc4z "
                "-global tc4z-soc.watchdog-boot-firmware=off");
            uint32_t before[6];
            bool permanent = clear < 2;

            qtest_writel(s, smm + 0x110, 1);
            qtest_writel(s, 0xf0064200, (1u << 19) | 100);
            qtest_writel(s, 0xf0064400, 0x10002);
            qtest_writel(s, 0xb0401000, 0x12345678);
            qtest_writel(s, 0xf4710000, 0);
            g_assert_cmphex(qtest_readl(s, 0xf4710000), ==, 0);
            qtest_writel(s, CPU_PC(3), 0x80600000);
            qtest_writel(s, CPU_BOOTCON(3), 0);
            qtest_clock_step(s, 1000);
            for (unsigned core = 0; core < 6; core++) {
                before[core] = qtest_readl(s, CPU_BASE(core) + 0x20);
                g_assert_cmpuint(before[core], >, 0);
            }
            smm_trigger_application(s, first, 3);
            g_assert_cmphex(qtest_readl(s, smm + 0x104), ==, 0x60);
            g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, 1u << (4 + 2 * first));
            g_assert_cmphex(qtest_readl(s, smm + 0x120 + 4 * first), ==, 0x6a);
            g_assert_cmphex(qtest_readl(s, 0xf0064400), ==, 0x10002);
            g_assert_cmphex(qtest_readl(s, 0xb0401000), ==, 0x12345678);
            g_assert_cmphex(qtest_readl(s, 0xf4710000), ==, 3);
            g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 1);
            for (unsigned core = 0; core < 6; core++) {
                g_assert_cmpuint(qtest_readl(s, CPU_BASE(core) + 0x20), ==, before[core]);
            }
            if (clear == 1) {
                qtest_writel(s, smm + 0x110, 1); /* CLRC leaves internal history. */
            } else if (clear == 2) {
                qtest_writeb(s, smm + 0x112, 1); /* CLRSMUIRF, including byte lanes. */
            } else if (clear == 3) {
                qtest_writel(s, smm + 0x114, 0x10402 | (1u << 24));
                qtest_writel(s, smm + 0xc0, 2);
                qtest_qmp_eventwait(s, "RESET");
            }
            /* SAFE0 and SAFE1 share the consecutive-reset history. */
            smm_trigger_application(s, first ^ 1, 7);
            g_assert_cmphex(qtest_readl(s, smm + 0xfc) & dwr, ==, permanent ? dwr : 0);
            if (permanent) {
                smm_check_permanent_cores(s);
                qtest_writel(s, smm + 0x110, 0x10001);
                g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, dwr);
                g_assert_cmphex(qtest_readl(s, smm + 0x100), ==, dwr);
                qtest_writel(s, smm + 0x114, 0x10402 | (1u << 24));
                qtest_writel(s, smm + 0xc0, 2); /* Warm reset cannot release hold. */
                qtest_clock_step(s, 1000);
                smm_check_permanent_cores(s);
                g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, dwr);
            } else {
                qtest_writel(s, CPU_PC(3), 0xa0012300);
                qtest_writel(s, CPU_BOOTCON(3), 0);
                g_assert_cmphex(qtest_readl(s, CPU_PC(3)), ==, 0xa0012300);
                g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 0);
            }
            qtest_system_reset(s); /* This machine's QMP reset models cold POR. */
            g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, 0);
            g_assert_cmphex(qtest_readl(s, smm + 0x104), ==, 4);
            qtest_writel(s, CPU_PC(3), 0xa0012300);
            qtest_writel(s, CPU_BOOTCON(3), 0);
            g_assert_cmphex(qtest_readl(s, CPU_PC(3)), ==, 0xa0012300);
            g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 0);
            qtest_quit(s);
        }
    }
}

static void test_smm_watchdog_application_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t smm = 0xf0060000;

    /* Default RT0 timeout reaction is RESET0, default SMM routing is App. */
    qtest_writel(s, SMU_SAFE(0), 0);
    qtest_writel(s, smm + 0x110, 1);
    for (unsigned cycle = 0; cycle < 2; cycle++) {
        qtest_writel(s, WTU_CTRLA(0), 0);
        g_assert_cmphex(qtest_readl(s, 0xf002411c), ==, 0x10);
        qtest_clock_step(s, 327660);
        qtest_qmp_eventwait(s, "RESET");
        g_assert_cmphex(qtest_readl(s, smm + 0x104), ==, 0x60);
        g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==,
                        0x10 | (cycle ? 1u << 21 : 0));
        g_assert_cmphex(qtest_readl(s, smm + 0x120), ==, 0x24a);
    }
    smm_check_permanent_cores(s);
    qtest_quit(s);
}

static void test_smm_held_smu_input_single_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t smm = 0xf0060000;
    const uint32_t dwr = 1u << 21;

    qtest_writel(s, smm + 0x110, 1);
    qtest_set_irq_in(s, "/machine/soc/smm", "smu-reset", 0, 1);
    qtest_qmp_eventwait(s, "RESET");
    g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, 0x10);

    /*
     * The source is still high and may publish the same level again. This is
     * not a second rising edge and must not trigger permanent reset.
     */
    qtest_set_irq_in(s, "/machine/soc/smm", "smu-reset", 0, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, smm + 0xfc) & dwr, ==, 0);

    qtest_set_irq_in(s, "/machine/soc/smm", "smu-reset", 0, 0);
    qtest_set_irq_in(s, "/machine/soc/smm", "smu-reset", 0, 1);
    qtest_qmp_eventwait(s, "RESET");
    g_assert_cmphex(qtest_readl(s, smm + 0xfc), ==, dwr | 0x10);
    qtest_quit(s);
}

static void test_smm_smu_routing(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xf0060000;

    for (unsigned n = 0; n < 4; n++) {
        for (unsigned reserved = 0; reserved < 2; reserved++) {
            unsigned unit = n / 2, output = n % 2;
            unsigned kind = reserved ? output + 1 : 0;

            qtest_writel(s, base + 0x114, kind << (9 + 3 * n));
            qtest_writel(s, base + 0x110, 1);
            qtest_writel(s, 0xf2000000, 0);
            smu_config(s, unit, 10, 15, output ? 14 : 6);
            qtest_writel(s, SMU_SAFE(unit), 0);
            qtest_writel(s, SMU_SAFE(unit), 0xf6);
            qtest_clock_step(s, 100);
            g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0);
            g_assert_cmphex(qtest_readl(s, 0xf2000000), ==, 0);
            g_assert_cmphex(qtest_readl(s, base + 0x120 + 4 * unit),
                            ==, 0x1ea << (10 * output));
            qtest_system_reset(s);
        }
    }
    qtest_quit(s);
}

static void test_smm_watchdog_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xf0060000, b = SMU_SAFE(0);

    smu_config(s, 0, 10, 18, 14); /* Default RT0, configured System Reset */
    qtest_writel(s, base + 0x114, 1u << 12);
    qtest_writel(s, base + 0x110, 1);
    qtest_writel(s, b, 0);
    qtest_writel(s, WTU_CTRLA(0), 0);
    g_assert_cmphex(qtest_readl(s, 0xf002411c), ==, 0x10);
    qtest_clock_step(s, 327659);
    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0);
    g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 8) + 0x18), ==, 0x81);
    qtest_clock_step(s, 1);
    qtest_qmp_eventwait(s, "RESET");
    g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0x50);
    g_assert_cmphex(qtest_readl(s, base + 0xfc), ==, 0x20);
    g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x92800);
    g_assert_cmphex(qtest_readl(s, b + 0x58), ==, 0x120a0000);
    g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x20);
    g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 8) + 0x1c), ==, 0x81);
    g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 10) + 0x1c), ==, 0x40000);
    g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 8) + 0x18), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xf002411c), ==, 0);
    qtest_writel(s, base + 0x110, 1u << 16);
    g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0xfc), ==, 0x20);
    qtest_quit(s);
}

static void test_vmt_lmu_clear(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    static const unsigned instance[] = { 0, 0, 1, 1, 3, 3 };
    static const unsigned shell[] = { 19, 20, 12, 13, 12, 13 };

    for (unsigned bank = 0; bank < 6; bank++) {
        uint64_t ram = 0xB0400000ULL + bank * 0x80000;
        qtest_writel(s, ram, 0xabc00000 | bank);
        qtest_writel(s, ram + 0x40000, 0x98700000 | bank);
        qtest_writel(s, ram + 0x7fffc, 0xdef00000 | bank);
    }
    for (unsigned bank = 0; bank < 6; bank++) {
        uint64_t base = 0xF0400000ULL + instance[bank] * 0x20000;
        uint64_t mc = base + 0x1000 + shell[bank] * 0x200;
        uint64_t ram = 0x90400000ULL + bank * 0x80000;
        uint32_t bit = 1U << shell[bank];

        qtest_writeb(s, base, 0);
        qtest_writel(s, base + 0x80, bit);
        qtest_writel(s, base + 0x8c, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0x8c) & bit, ==, 0);
        qtest_writel(s, mc + 0xc, 0x8001);
        qtest_writel(s, mc + 0xc, 0x8000); /* Software clears START. */
        qtest_writeb(s, base, 1);
        qtest_clock_step(s, 1000000);
        g_assert_cmphex(qtest_readl(s, base + 0x8c) & bit, ==, 0);
        g_assert_cmphex(qtest_readl(s, ram), ==, 0xabc00000 | bank);
        qtest_writeb(s, base, 0);
        qtest_clock_step(s, 1000000);
        g_assert_cmphex(qtest_readl(s, base + 0x8c) & bit, ==, bit);
        g_assert_cmphex(qtest_readl(s, mc + 0x10), ==, 1);
        g_assert_cmphex(qtest_readl(s, ram), ==, 0);
        g_assert_cmphex(qtest_readl(s, ram + 0x40000), ==, 0);
        g_assert_cmphex(qtest_readl(s, ram + 0x7fffc), ==, 0);
        if (bank < 5) {
            g_assert_cmphex(qtest_readl(s, ram + 0x80000), ==,
                            0xabc00000 | (bank + 1));
        }
        /* Single read after clear must reset DONE while it is pending. */
        qtest_writel(s, mc, 0x1001);
        qtest_writel(s, mc + 4, 0);
        qtest_writel(s, mc + 0x14, 0);
        qtest_writel(s, mc + 0xc, 9);
        qtest_writel(s, mc + 0xc, 8);
        g_assert_cmphex(qtest_readl(s, base + 0x8c) & bit, ==, 0);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x8c) & bit, ==, bit);
        qtest_writel(s, base + 0x80, 0);
    }

    /* Unknown memory shells cannot report a successful memory clear. */
    qtest_writel(s, 0xF0400080, 1);
    qtest_writel(s, 0xF040100c, 0x8001);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, 0xF040008c) & 1, ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xF0401010), ==, 2);

    /* Disabling a shell cancels an in-flight clear without touching RAM. */
    qtest_writel(s, 0xB0400000, 0x12345678);
    qtest_writel(s, 0xF0400080, 1U << 19);
    qtest_writel(s, 0xF040360c, 0x8001);
    qtest_writel(s, 0xF0400080, 0);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, 0xB0400000), ==, 0x12345678);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0xF0400000), ==, 3);
    g_assert_cmphex(qtest_readl(s, 0xF040008c), ==, 0);
    qtest_quit(s);
}

static void test_adc_control(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF5000000;

    qtest_writel(s, base, 0);
    g_assert_cmphex(qtest_readl(s, base), ==, 0);
    qtest_writel(s, base, 1);
    g_assert_cmphex(qtest_readl(s, base), ==, 3);
    for (unsigned apu = 0; apu < 16; apu++) {
        qtest_writel(s, base + 0x80 + apu * 4, 0x8000000c | apu << 24);
        qtest_writel(s, base + 0xc0 + apu * 0x20, 1U << apu);
    }
    for (unsigned apu = 0; apu < 16; apu++) {
        g_assert_cmphex(qtest_readl(s, base + 0x80 + apu * 4), ==,
                        4 | apu << 24);
        g_assert_cmphex(qtest_readl(s, base + 0xc0 + apu * 0x20), ==,
                        1U << apu);
    }
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base + 0xbc), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x2a0), ==, 0);
    qtest_quit(s);
}

static void egtm_setup_at(QTestState *s, uint64_t wrapper, uint64_t base);

static void test_egtm_access_config(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF90E0000;
    g_autofree char *dir = g_dir_make_tmp("tc4z-egtm-reset-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *to;
    static const unsigned ap[] = {
        0x20, 0x44, 0x68, 0x1d0, 0x1f4, 0x218, 0x23c,
    };

    /* DISS follows DISR; a status-only write cannot disable the module. */
    qtest_writel(s, base, 2);
    g_assert_cmphex(qtest_readl(s, base), ==, 0);
    qtest_writel(s, base, 9);
    g_assert_cmphex(qtest_readl(s, base), ==, 11);

    qtest_writel(s, base + 0x1c, 0x8123000c);
    qtest_writel(s, base + 0x1c, 0x04560003);
    g_assert_cmphex(qtest_readl(s, base + 0x1c), ==, 0x01230004);
    qtest_writel(s, base + 0x1c, 0xb);
    g_assert_cmphex(qtest_readl(s, base + 0x1c), ==, 0x01230003);

    /* Bootloader writes each group's WRA, RDA and PROT separately. */
    for (unsigned i = 0; i < G_N_ELEMENTS(ap); i++) {
        qtest_writel(s, base + ap[i], 0x8000000c | i << 24);
        qtest_writel(s, base + ap[i] + 4, 1U << i);
        qtest_writel(s, base + ap[i] + 8, UINT32_MAX);
        qtest_writel(s, base + ap[i] + 12, 0x12340000 | i);
        qtest_writel(s, base + ap[i] + 20, UINT32_MAX);
        qtest_writel(s, base + ap[i] + 24, UINT32_MAX);
        /* Reserved padding must not alias the following protection group. */
        qtest_writel(s, base + ap[i] + 28, UINT32_MAX);
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(ap); i++) {
        g_assert_cmphex(qtest_readl(s, base + ap[i]), ==, 4 | i << 24);
        g_assert_cmphex(qtest_readl(s, base + ap[i] + 4), ==, 1U << i);
        g_assert_cmphex(qtest_readl(s, base + ap[i] + 8), ==, 0xff);
        g_assert_cmphex(qtest_readl(s, base + ap[i] + 12), ==, 0x12340000 | i);
        g_assert_cmphex(qtest_readl(s, base + ap[i] + 20), ==, 0x00ff00ff);
        g_assert_cmphex(qtest_readl(s, base + ap[i] + 24), ==, 0x00ff00ff);
    }
    /*
     * KRST is write-one-set and, like other TC4x wrappers, requires both
     * request registers. Completion is sticky until RST_CTRLB.STATCLR.
     */
    egtm_setup_at(s, base, 0xF9080000);
    qtest_writel(s, 0xF9080100, 0x3f);
    qtest_writel(s, 0xF9081020, 0x12345678);
    qtest_writel(s, base + 0x10, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0);
    qtest_writel(s, base + 0x14, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x10), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0xF9080100), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xF9081020), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x1c), ==, 0x01230003);

    /* STATCLR clears sticky status but cannot cancel pending requests. */
    qtest_writel(s, base + 0x14, 1U << 31);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0);
    qtest_writel(s, base + 0x10, 1);
    qtest_writel(s, base + 0x14, 1U << 31);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x10), ==, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0);
    qtest_writel(s, base + 0x14, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 1);

    /* A selected global reset group also resets the kernel. */
    qtest_writel(s, base + 0x14, 1U << 31);
    qtest_writel(s, base + 0x10, 1U << 8);
    qtest_set_irq_in(s, "/machine/soc", "reset-group", 0, 1);
    qtest_set_irq_in(s, "/machine/soc", "reset-group", 0, 0);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0x101);

    /* Clock disable holds the reset request until CLC is enabled again. */
    qtest_writel(s, base + 0x14, 1U << 31);
    qtest_writel(s, base, 3);
    qtest_writel(s, base + 0x10, 1);
    qtest_writel(s, base + 0x14, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x10), ==, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0);

    /* A pending reset timer and its request bits survive migration. */
    to = qtest_init("-machine tc4z -incoming defer");
    qtest_clock_set(to, qtest_clock_step(s, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }",
        uri);
    qtest_qmp_assert_success(s,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(s);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, base), ==, 3);
    g_assert_cmphex(qtest_readl(to, base + 0x10), ==, 1);
    g_assert_cmphex(qtest_readl(to, base + 0x14), ==, 1);
    g_assert_cmphex(qtest_readl(to, base + 0x18), ==, 0);
    qtest_writel(to, base, 0);
    qtest_clock_step(to, 1000);
    g_assert_cmphex(qtest_readl(to, base + 0x10), ==, 0);
    g_assert_cmphex(qtest_readl(to, base + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(to, base + 0x18), ==, 1);

    qtest_system_reset(to);
    g_assert_cmphex(qtest_readl(to, base), ==, 3);
    g_assert_cmphex(qtest_readl(to, base + 0x18), ==, 0);
    g_assert_cmphex(qtest_readl(to, base + 0x1c), ==, 0);
    g_assert_cmphex(qtest_readl(to, base + 0x23c), ==, 0);
    g_assert_cmphex(qtest_readl(to, base + 0x240), ==, 0);
    qtest_quit(s);
    qtest_quit(to);
    g_rmdir(dir);
}

static void egtm_setup_at(QTestState *s, uint64_t wrapper, uint64_t base)
{
    /* 100 MHz input, all clusters /1, GCLK 1:1, FXCLK from GCLK. */
    uint32_t ccu = qtest_readl(s, 0xF0064414);
    qtest_writel(s, 0xF0064414, (ccu & ~0xf000U) | 0x1000);
    qtest_writel(s, wrapper, 0);
    qtest_writel(s, base + 0x2c, 0x15);
    qtest_writel(s, base + 0x84, 1);
    qtest_writel(s, base + 0x88, 1);
    qtest_writel(s, base + 0x8c, 0);
    qtest_writel(s, base + 0xc4, 0);
    qtest_writel(s, base + 0x80, (2U << 22) | 2);
    for (unsigned cluster = 0; cluster < 3; cluster++) {
        qtest_writel(s, base + 0x41f8 + cluster * 0x20000, 7);
    }
}

static void egtm_setup(QTestState *s)
{
    egtm_setup_at(s, 0xF90E0000, 0xF9080000);
}

static void egtm_tbu_pulse(QTestState *s, unsigned input)
{
    qtest_set_irq_in(s, "/machine/soc/egtm", "tbu-subinc", input, 1);
    qtest_set_irq_in(s, "/machine/soc/egtm", "tbu-subinc", input, 0);
}

static void test_tc49_egtm_tbu_ch3(void)
{
    QTestState *s = qtest_init("-machine tc49 "
                              "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t wrapper = 0xE90E0000, base = 0xE9080000;
    g_autofree char *dir = g_dir_make_tmp("tc49-egtm-tbu-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *to;

    egtm_setup_at(s, wrapper, base);

    /* CH1 forward counter drives CH3; three edges wrap a modulo-3 counter. */
    qtest_writel(s, base + 0x10c, 1);
    qtest_writel(s, base + 0x110, 0);
    qtest_writel(s, base + 0x11c, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x11c), ==, 1);
    qtest_writel(s, base + 0x120, 0);
    qtest_writel(s, base + 0x124, 3);
    qtest_writel(s, base + 0x100, (2U << 2) | (2U << 6));
    g_assert_cmphex(qtest_readl(s, base + 0x100), ==, 0xcc);
    qtest_set_irq_in(s, "/machine/soc/egtm", "tbu-dir", 0, 0);
    egtm_tbu_pulse(s, 0);
    egtm_tbu_pulse(s, 0);
    egtm_tbu_pulse(s, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x110), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 3);

    /* BASE is read-only while the source channel is running. */
    qtest_writel(s, base + 0x110, 0x55);
    g_assert_cmphex(qtest_readl(s, base + 0x110), ==, 3);

    /* Switch CH3 to CH2 and verify backward capture at zero. */
    qtest_writel(s, base + 0x100, 1U << 6);
    qtest_writel(s, base + 0x11c, 1U << 4);
    qtest_writel(s, base + 0x120, 1);
    qtest_writel(s, base + 0x124, 7);
    qtest_writel(s, base + 0x114, 1);
    qtest_writel(s, base + 0x118, 4);
    qtest_writel(s, base + 0x100, (2U << 4) | (2U << 6));
    g_assert_cmphex(qtest_readl(s, base + 0x100), ==, 0xfc);
    qtest_set_irq_in(s, "/machine/soc/egtm", "tbu-dir", 1, 1);
    egtm_tbu_pulse(s, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x118), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 7);
    g_assert_cmphex(qtest_readl(s, base + 0x128), ==, 3);

    /* CH3 selection, direction and capture survive migration. */
    to = qtest_init("-machine tc49 -incoming defer "
                    "-global tc4z-soc.watchdog-boot-firmware=off");
    qtest_clock_set(to, qtest_clock_step(s, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }",
        uri);
    qtest_qmp_assert_success(s,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(s);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, base + 0x11c), ==, 0x11);
    g_assert_cmphex(qtest_readl(to, base + 0x120), ==, 7);
    g_assert_cmphex(qtest_readl(to, base + 0x128), ==, 3);
    egtm_tbu_pulse(to, 1);
    g_assert_cmphex(qtest_readl(to, base + 0x118), ==, 2);
    g_assert_cmphex(qtest_readl(to, base + 0x120), ==, 6);
    g_assert_cmphex(qtest_readl(to, base + 0x128), ==, 3);

    qtest_quit(s);
    qtest_quit(to);
    g_rmdir(dir);
}

static void test_egtm_time_irq(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF9080000, tom = base + 0x1000;
    const uint64_t src = 0xF4433f20;
    const uint32_t src_config = (1U << 11) | 77;

    egtm_setup(s);
    /* Cluster /2, GCLK /2, CLK0 /5: 5 MHz (200 ns per tick). */
    qtest_writel(s, base + 0x2c, 0x2a);
    qtest_writel(s, base + 0x84, 2);
    qtest_writel(s, base + 0x8c, 4);
    qtest_writel(s, base + 0xc4, 1);
    qtest_writel(s, base + 0x100, 2);
    g_assert_cmphex(qtest_readl(s, base + 0x80), ==, 0xc00003);
    g_assert_cmphex(qtest_readl(s, base + 0x100), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x41f8), ==, 0x20007);
    qtest_writel(s, src, src_config);
    qtest_writel(s, tom + 0xc, 10);
    qtest_writel(s, tom + 0x10, 4);
    qtest_writel(s, tom + 0x20, 1);
    qtest_writel(s, tom + 0x28, 2);
    qtest_writel(s, base + 0x1474, 2);
    for (unsigned ns = 0; ns < 200; ns++) {
        qtest_clock_step(s, 1);
        qtest_readl(s, tom + 0x14);
    }
    g_assert_cmpuint(qtest_readl(s, tom + 0x14), ==, 1);
    g_assert_cmpuint(qtest_readl(s, base + 0x108), ==, 1);
    qtest_clock_step(s, 600);
    g_assert_cmpuint(qtest_readl(s, tom + 0x14), ==, 4);
    /* A disabled CCU1 interrupt still sets its notification bit. */
    g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 2);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_clock_step(s, 1200);
    g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 3);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    g_assert_cmpuint(qtest_readl(s, tom + 0x14), ==, 0);
    /* Acknowledge both device and SRC; the next period raises a new IRQ. */
    qtest_writel(s, tom + 0x1c, 1);
    g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 2);
    qtest_writel(s, src, src_config | (1U << 25));
    qtest_clock_step(s, 1999);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    /* Clock and module gates freeze both counters without losing phase. */
    qtest_writel(s, base + 0x80, 1);
    uint32_t tbu = qtest_readl(s, base + 0x108);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, base + 0x108), ==, tbu);
    g_assert_cmpuint(qtest_readl(s, tom + 0x14), ==, 0);
    qtest_writel(s, base + 0x80, 2);
    qtest_clock_step(s, 100);
    qtest_writel(s, 0xF90E0000, 1);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, tom + 0x14), ==, 0);
    qtest_writel(s, 0xF90E0000, 0);
    qtest_clock_step(s, 100);
    g_assert_cmpuint(qtest_readl(s, tom + 0x14), ==, 1);
    qtest_writel(s, base + 0x1474, 1);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, tom + 0x14), ==, 1);
    /* Input clock /2 propagates to the already running TBU. */
    uint32_t ccu = qtest_readl(s, 0xF0064414);
    qtest_writel(s, 0xF0064414, (ccu & ~0xf000U) | 0x2000);
    tbu = qtest_readl(s, base + 0x108);
    qtest_clock_step(s, 4000);
    g_assert_cmpuint(qtest_readl(s, base + 0x108) - tbu, ==, 10);
    qtest_writel(s, 0xF0064414, ccu & ~0xf000U);
    tbu = qtest_readl(s, base + 0x108);
    qtest_clock_step(s, 4000);
    g_assert_cmpuint(qtest_readl(s, base + 0x108), ==, tbu);
    qtest_system_reset(s);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, tom + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(s, src), ==, 0);
    qtest_quit(s);
}

static void test_egtm_tim_write_capture(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF9080000;
    const uint64_t tim = base + 0x800;
    const uint64_t in_src = base + 0xc04;
    const uint64_t src = 0xF4433f20;
    const uint32_t src_config = (1U << 11) | 55;
    g_autofree char *dir = g_dir_make_tmp("tc4z-tim-capture-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *to;
    uint32_t before, after, captured;

    egtm_setup(s);
    qtest_writel(s, src, src_config);
    /* TBU0 runs at 100 MHz and starts at 0x1000. */
    qtest_writel(s, base + 0x104, 0);
    qtest_writel(s, base + 0x108, 0x1000);
    qtest_writel(s, base + 0x100, 2);
    /*
     * TIM0 channel 0: TIEM, capture both edges, capture TBU_TS0 into
     * GPR0/GPR1, level interrupt on NEWVAL.
     */
    qtest_writel(s, tim + 0x24, (2U << 1) | (1U << 14) | 1);
    qtest_writel(s, tim + 0x30, 1);
    /*
     * Select software input initially low. MODE/VAL use two-bit commands:
     * 01 changes state to zero and 10 changes state to one.
     */
    qtest_writel(s, in_src, 0x9);
    g_assert_cmphex(qtest_readl(s, in_src), ==, 0xc);
    g_assert_cmphex(qtest_readl(s, base + 0xc00) & 0x10101, ==, 0);
    qtest_clock_step(s, 1000);
    before = qtest_readl(s, base + 0x108);

    /* A write that changes VAL_0 from zero to one is a rising capture. */
    qtest_writel(s, in_src, 0xe);
    after = qtest_readl(s, base + 0x108);
    g_assert_cmphex(qtest_readl(s, in_src), ==, 0xf);
    g_assert_cmphex(qtest_readl(s, base + 0xc00) & 0x10101, ==, 0x10101);
    g_assert_cmphex(qtest_readl(s, tim + 0x2c), ==, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    g_assert_cmphex(qtest_readl(s, tim + 0x8), ==, 1);
    captured = qtest_readl(s, tim + 4);
    g_assert_cmphex(captured & 0xffffff, >=, before & 0xffffff);
    g_assert_cmphex(captured & 0xffffff, <=, after & 0xffffff);
    captured = qtest_readl(s, tim);
    g_assert_cmphex(captured & 0xffffff, >=, before & 0xffffff);
    g_assert_cmphex(captured & 0xffffff, <=, after & 0xffffff);
    /* Reading GPR0 acknowledges NEWVAL. */
    g_assert_cmphex(qtest_readl(s, tim + 0x2c), ==, 0);
    qtest_writel(s, src, src_config | (1U << 25));
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);

    /* Software selector state and TIEM counters survive migration. */
    to = qtest_init("-machine tc4z -incoming defer");
    qtest_clock_set(to, qtest_clock_step(s, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }",
        uri);
    qtest_qmp_assert_success(s,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(s);
    tc4z_wait_migration(to);
    qtest_writel(to, src, src_config);
    g_assert_cmphex(qtest_readl(to, in_src), ==, 0xf);
    g_assert_cmphex(qtest_readl(to, tim + 0x8), ==, 1);

    /* Change VAL_0 from one to zero; ISL=1 also captures falling edges. */
    qtest_writel(to, in_src, 0xd);
    g_assert_cmphex(qtest_readl(to, in_src), ==, 0xc);
    g_assert_cmphex(qtest_readl(to, base + 0xc00) & 0x10101, ==, 0);
    g_assert_cmphex(qtest_readl(to, tim + 0x8), ==, 2);
    g_assert_cmphex(qtest_readl(to, tim + 0x2c), ==, 1);
    g_assert_cmphex(qtest_readl(to, src) & (1U << 24), ==, 1U << 24);
    g_assert_cmphex(qtest_readl(to, tim + 0xc) & 0xffff, ==, 2);
    (void)qtest_readl(to, tim + 4);
    (void)qtest_readl(to, tim);
    qtest_writel(to, src, src_config | (1U << 25));

    /* Forced TIM interrupt sets the requested notification bit. */
    qtest_writel(to, tim + 0x34, 1);
    g_assert_cmphex(qtest_readl(to, tim + 0x2c), ==, 1);
    g_assert_cmphex(qtest_readl(to, src) & (1U << 24), ==, 1U << 24);

    qtest_quit(s);
    qtest_quit(to);
    g_rmdir(dir);
}

static void test_egtm_groups_shadow(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    egtm_setup(s);
    for (unsigned cluster = 0; cluster < 3; cluster++) {
        uint64_t base = 0xF9080000 + cluster * 0x20000;
        uint64_t tom = base + 0x1000 + 15 * 0x40;
        uint64_t tgc = base + 0x14b0;
        uint64_t src = 0xF4433f20 + (cluster * 8 + 7) * 4;

        qtest_writel(s, src, (1U << 11) | 61);
        /* Group 1, channel 15, FXCLK1 = 100 MHz /16. */
        qtest_writel(s, tom + 4, 10);
        qtest_writel(s, tom + 8, 5);
        qtest_writel(s, tom + 0x30, 1U << 12);
        qtest_writel(s, tom + 0x20, 1);
        qtest_writel(s, tom + 0x28, 0);
        qtest_writel(s, tgc + 0x40, 2U << 14);
        qtest_writel(s, tgc + 8, (2U << 30) | (2U << 14));
        qtest_writel(s, tgc, (2U << 30) | 1);
        g_assert_cmphex(qtest_readl(s, tgc + 0x44), ==, 3U << 14);
        g_assert_cmphex(qtest_readl(s, tom + 0xc), ==, 10);
        g_assert_cmphex(qtest_readl(s, tom), ==, 1U << 12);
        /* Reserved channel padding cannot change a neighboring register. */
        qtest_writel(s, tom + 0x3c, UINT32_MAX);
        qtest_writel(s, tgc + 0x10, UINT32_MAX);
        qtest_clock_step(s, 1600);
        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
        qtest_writel(s, src, (1U << 25) | (1U << 11) | 61);
        for (unsigned i = 0; i < 3; i++) {
            qtest_readl(s, tom + 0x1c);
        }
        /* Reads must not relatch a level already acknowledged at SRC. */
        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
        qtest_writel(s, tom + 0x1c, 3);
        /* GPT software one-shot: shadow CM0=0 stops after this period. */
        qtest_writel(s, tom + 4, 0);
        qtest_clock_step(s, 1600);
        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
        g_assert_cmpuint(qtest_readl(s, tom + 0xc), ==, 0);
        qtest_writel(s, tom + 0x1c, 3);
        qtest_writel(s, src, (1U << 25) | (1U << 11) | 61);
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, tom + 0x14), ==, 0);
        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
        qtest_writel(s, tom + 0x24, 1);
        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
        g_assert_cmphex(qtest_readl(s, tom + 0x24), ==, 0);
    }
    qtest_quit(s);
}

static void test_egtm_pwm(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t tom = 0xF9081000, tgc = 0xF9081430;

    egtm_setup(s);
    for (unsigned sl = 0; sl < 2; sl++) {
        qtest_writel(s, tgc + 0x44, 1);
        qtest_writel(s, tom, sl << 11);
        qtest_writel(s, tom + 0xc, 100);
        qtest_writel(s, tom + 0x10, 25);
        qtest_writel(s, tom + 0x14, 0);
        qtest_writel(s, tgc + 0x40, 2);
        qtest_writel(s, tgc + 0x48, 2);
        g_assert_cmphex(qtest_readl(s, tgc + 0x40), ==, 2);
        qtest_writel(s, tgc, 1);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, !sl);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, sl);
        /* OL is read-only; forcing an IRQ must not change the waveform. */
        qtest_writel(s, tom + 0x18, UINT32_MAX);
        qtest_writel(s, tom + 0x24, 3);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, sl);
        qtest_clock_step(s, 250);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, !sl);
        /* No pending commands must leave existing enable status unchanged. */
        qtest_writel(s, tgc + 0x40, 0);
        qtest_writel(s, tgc + 0x48, 0);
        qtest_writel(s, tgc, 1);
        g_assert_cmphex(qtest_readl(s, tgc + 0x44), ==, 3);
        g_assert_cmphex(qtest_readl(s, tgc + 0x4c), ==, 3);
        qtest_clock_step(s, 750);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, sl);
        /* FREEZE retains the last output on channel disable. */
        qtest_writel(s, tom, (sl << 11) | (1U << 31));
        qtest_writel(s, tgc + 0x44, 1);
        qtest_clock_step(s, 2000);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, sl);
        qtest_writel(s, tgc + 0x4c, 1);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, !sl);
        qtest_writel(s, tgc + 0x4c, 2);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, sl);
        qtest_writel(s, tom, sl << 11);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, !sl);
        qtest_writel(s, tgc + 0x44, 2);
        /* 0% and 100% duty have no narrow opposite-polarity glitches. */
        qtest_writel(s, tom + 0x10, 0);
        qtest_clock_step(s, 2000);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, !sl);
        qtest_writel(s, tom + 0x10, 100);
        qtest_clock_step(s, 2000);
        g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, sl);
        qtest_writel(s, tom + 0xc, 1);
        qtest_writel(s, tom + 0x1c, 3);
        qtest_clock_step(s, 2000);
        g_assert_cmphex(qtest_readl(s, tom + 0x14), ==, 0);
        g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 0);
    }
    /* Unrouted PWM needs no host callback per period; reads still see time. */
    qtest_writel(s, tom, 0x80000800);
    qtest_writel(s, tom + 0xc, 100);
    qtest_writel(s, tom + 0x10, 25);
    qtest_writel(s, tom + 0x14, 0);
    qtest_clock_step(s, 10000000037LL);
    g_assert_cmphex(qtest_readl(s, tom + 0x14), ==, 3);
    g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, 1);
    g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 3);
    qtest_clock_step(s, 13);
    g_assert_cmphex(qtest_readl(s, tom + 0x14), ==, 5);
    qtest_quit(s);
}

static void test_egtm_irq_modes(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t tom = 0xF9081000, src = 0xF4433f20;
    const uint32_t config = (1U << 11) | 63;

    egtm_setup(s);
    qtest_writel(s, src, config);
    qtest_writel(s, tom + 0x28, 1);
    qtest_writel(s, tom + 0x24, 3);
    /* Pulse mode retains masked events, but auto-clears enabled events. */
    g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 3);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_writel(s, tom + 0x20, 1);
    g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 2);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_writel(s, tom + 0x24, 3);
    g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 2);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    qtest_writel(s, src, config | (1U << 25));
    qtest_writel(s, tom + 0x20, 0);
    qtest_writel(s, tom + 0x1c, 3);
    qtest_writel(s, tom + 0x28, 3);
    qtest_writel(s, tom + 0x20, 3);
    qtest_writel(s, tom + 0x24, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    qtest_writel(s, src, config | (1U << 25));
    qtest_writel(s, tom + 0x24, 2);
    g_assert_cmphex(qtest_readl(s, tom + 0x1c), ==, 3);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    /* Single-pulse waits until all enabled notifications in the set clear. */
    qtest_writel(s, tom + 0x1c, 1);
    qtest_writel(s, tom + 0x24, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_writel(s, tom + 0x1c, 3);
    qtest_writel(s, tom + 0x24, 2);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    qtest_quit(s);
}

static void test_nvmr_status(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    static const uint64_t bases[] = {
        0xF8080000, 0xF80C0000,
        0xF8410000, 0xF8420000, 0xF8450000, 0xF8460000,
        0xF8490000, 0xF84A0000, 0xF84D0000, 0xF84E0000,
        0xF8510000, 0xF8520000, 0xF8550000, 0xF8560000, 0xF8590000,
    };

    for (unsigned bank = 0; bank < ARRAY_SIZE(bases); bank++) {
        uint64_t base = bases[bank];
        g_assert_cmphex(qtest_readl(s, base + 0x78), ==, 0);
        qtest_writel(s, base + 8, bank);
        qtest_writel(s, base + 0x78, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0x78), ==, 0);
        /* Unsupported programming must report error, not DONE/success. */
        qtest_writel(s, base + 0x74, 1);
        qtest_writel(s, base + 0x74, 2);
        g_assert_cmphex(qtest_readl(s, base + 0x78), ==, 8);
        qtest_writel(s, base + 0x7c, 2);
        g_assert_cmphex(qtest_readl(s, base + 0x78), ==, 0);
    }
    for (unsigned bank = 0; bank < ARRAY_SIZE(bases); bank++) {
        g_assert_cmphex(qtest_readl(s, bases[bank] + 8), ==, bank);
    }
    g_assert_cmphex(qtest_readl(s, 0xAE000000), ==, UINT32_MAX);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0xF8590008), ==, 0);
    qtest_quit(s);
}

static void test_audio_pll(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t con0 = 0xF006470C, stat = 0xF006471C;

    g_assert_cmphex(qtest_readl(s, stat), ==, 0);
    qtest_writel(s, stat, 3);
    g_assert_cmphex(qtest_readl(s, stat), ==, 0);
    qtest_writel(s, con0 + 4, 1);
    qtest_writel(s, con0 + 8, (39 << 12) | 0x800);
    qtest_writel(s, con0, 3);
    g_assert_cmphex(qtest_readl(s, con0), ==, 1);
    g_assert_cmphex(qtest_readl(s, stat), ==, 1);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, stat), ==, 3);
    QDict *reply = qtest_qmp(s,
        "{'execute':'qom-get', 'arguments': {"
        "'path':'/machine/soc/clock/fapll', 'property':'qtest-clock-period'}}");
    g_assert_false(qdict_haskey(reply, "error"));
    /* 25 MHz reference * 40.5 / 2 = 506.25 MHz. */
    g_assert_cmpuint(qdict_get_int(reply, "return"), ==,
                     (1000000000ULL << 32) / 506250000);
    qobject_unref(reply);
    qtest_writel(s, con0, 3); /* Restart lock detection. */
    g_assert_cmphex(qtest_readl(s, stat), ==, 1);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, stat), ==, 3);
    qtest_writel(s, 0xF0064400, 0x01010001);
    g_assert_cmphex(qtest_readl(s, 0xF0064404), ==, 0x01010001);
    qtest_writel(s, con0, 0);
    g_assert_cmphex(qtest_readl(s, stat), ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, con0 + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xF0064404), ==, 0x10001);
    qtest_quit(s);
}

static void test_ramp_clock(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t ramp = 0xF0064200;
    const uint32_t power = 1U << 19;

    g_assert_cmphex(qtest_readl(s, ramp + 12) & 0x01800000, ==, 0);
    qtest_writel(s, ramp, power | 400);
    qtest_writel(s, 0xF0064400, 0x10002); /* System source = RAMP. */
    uint32_t start = qtest_readl(s, CPU_BASE(0) + 0x20);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20) - start, ==, 50);
    qtest_writel(s, ramp, power | (1 << 16) | 400);
    g_assert_cmphex(qtest_readl(s, ramp), ==, power | 400);
    g_assert_cmphex(qtest_readl(s, ramp + 12), ==, 0x01820000);
    start = qtest_readl(s, CPU_BASE(0) + 0x20);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20) - start, ==, 200);
    /* A new UFL with Stop must not itself change the output frequency. */
    qtest_writel(s, ramp, power | (3 << 16) | 500);
    start = qtest_readl(s, CPU_BASE(0) + 0x20);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20) - start, ==, 200);
    qtest_writel(s, ramp, power | (2 << 16) | 400);
    g_assert_cmphex(qtest_readl(s, ramp + 12), ==, 0x01810000);
    start = qtest_readl(s, CPU_BASE(0) + 0x20);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20) - start, ==, 50);
    qtest_writel(s, ramp, 400);
    start = qtest_readl(s, CPU_BASE(0) + 0x20);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20), ==, start);
    qtest_writel(s, 0xF0064510, 0x11000000);
    g_assert_cmphex(qtest_readl(s, 0xF0064510), ==, 0x10000000);
    qtest_writel(s, 0xF0064510, 0x10200000);
    g_assert_cmphex(qtest_readl(s, 0xF0064510), ==, 0x10200000);
    qtest_writel(s, 0xF0064500, 0xcfff);
    g_assert_cmphex(qtest_readl(s, 0xF0064500), ==, 0xcfff);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0xF0064510), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xF0064500), ==, 0);
    qtest_quit(s);

    s = qtest_init("-machine KIT_A3G_TC4D7_LITE");
    qtest_writel(s, 0xF0064510, 0x10200000);
    g_assert_cmphex(qtest_readl(s, 0xF0064510), ==, 0x10000000);
    qtest_quit(s);
}

#define I2C_BASE(n) (0xF44C0000ULL + (n) * 0x20000)

static void test_egtm_icm(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    static const unsigned channels[] = { 0, 15, 16, 31, 32, 47 };
    for (unsigned i = 0; i < ARRAY_SIZE(channels); i++) {
        unsigned ch = channels[i];
        uint64_t base = 0xF9081000ULL + (ch / 16) * 0x20000 +
                        (ch % 16) * 0x40;
        uint64_t icm = 0xF90805A0ULL + (ch / 32) * 4;
        uint32_t pending = 1U << (ch % 32);
        qtest_writel(s, base + 0x28, 2); /* Pulse-notify mode, used by MCAL. */
        qtest_writel(s, base + 0x20, 1);
        qtest_writel(s, base + 0x24, 1);
        g_assert_cmphex(qtest_readl(s, icm), ==, pending);
        qtest_writel(s, icm, 0);
        g_assert_cmphex(qtest_readl(s, icm), ==, pending);
        qtest_writel(s, base + 0x1c, 1);
        g_assert_cmphex(qtest_readl(s, icm), ==, 0);
        qtest_writel(s, base + 0x20, 0);
        qtest_writel(s, base + 0x24, 1);
        g_assert_cmphex(qtest_readl(s, icm), ==, 0);
    }
    qtest_quit(s);
}

static void i2c_test_init(QTestState *s, uint64_t base)
{
    uint32_t ccu = qtest_readl(s, 0xF0064420);
    qtest_writel(s, 0xF0064420, (ccu & ~0x0f000000U) | 0x01000000);
    qtest_writel(s, base + 0x10000, 0);
    qtest_writel(s, base, 0x100);
    qtest_writel(s, base + 0x10, 0); /* Enter configuration mode. */
    qtest_writel(s, base + 0x18, 0x200f7);
    qtest_writel(s, base + 0x20, 0x80000);
    qtest_writel(s, base + 0x28, 0x30000);
    qtest_writel(s, base + 0x60, 0xf);
    qtest_writel(s, base + 0x70, 0x7f);
    qtest_writel(s, base + 0x84, 0x3f);
    qtest_writel(s, base + 0x10, 1);
}

static void i2c_test_step(QTestState *s, unsigned bytes)
{
    /* fI2C=100 MHz, INC=2 DEC=247 RMC=1: one byte takes 22.5 us. */
    for (unsigned i = 0; i < bytes; i++) {
        qtest_clock_step(s, 25000);
    }
}

static void i2c_test_stop(QTestState *s, uint64_t base)
{
    qtest_writel(s, base + 0x78, 0x7f);
    qtest_writel(s, base + 0x14, 2);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0);
    i2c_test_step(s, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x20);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0);
    qtest_writel(s, base + 0x78, 0x7f);
    qtest_writel(s, base + 0x8c, 0xf);
}

static void i2c_test_send(QTestState *s, uint64_t base, unsigned bytes,
                          uint32_t word)
{
    qtest_writel(s, base + 0x78, 0x7f);
    qtest_writel(s, base + 0x34, bytes);
    g_assert_cmphex(qtest_readl(s, base + 0x80) & 0xf, ==, 1);
    qtest_writel(s, base + 0x8000, word);
    qtest_writel(s, base + 0x8c, 0xf);
    i2c_test_step(s, bytes);
}

static uint32_t i2c_test_read_pair(QTestState *s, uint8_t address, uint8_t reg)
{
    uint64_t base = I2C_BASE(0);
    uint32_t data;
    i2c_test_send(s, base, 2, (reg << 8) | (address << 1));
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x20);
    qtest_writel(s, base + 0x14, 1); /* Repeated START, retain bus ownership. */
    qtest_writel(s, base + 0x2c, 2);
    i2c_test_send(s, base, 1, (address << 1) | 1);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x40);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 6);
    i2c_test_step(s, 2);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x60);
    g_assert_cmphex(qtest_readl(s, base + 0x80) & 0xf, ==, 1);
    g_assert_cmpuint(qtest_readl(s, base + 0x30), ==, 2);
    data = qtest_readl(s, base + 0xc000);
    qtest_writel(s, base + 0x8c, 0xf);
    i2c_test_stop(s, base);
    return data;
}

static void test_i2c_control(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    for (unsigned i = 0; i < 3; i++) {
        uint64_t base = I2C_BASE(i);
        g_assert_cmphex(qtest_readl(s, base + 0x10000), ==, 3);
        qtest_writel(s, base + 0x10020, 0x8005000c);
        qtest_writel(s, base + 0x10020, 9); /* Run -> Config. */
        g_assert_cmphex(qtest_readl(s, base + 0x10020), ==, 0x50001);
        qtest_writel(s, base + 0x10020, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x10020), ==, 0x50001);
        qtest_writel(s, base + 0x10044, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0x10044), ==, 0xff);
        i2c_test_init(s, base);
        g_assert_cmphex(qtest_readl(s, base + 0x10000), ==, 0);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x100);
        g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0x200f7);
        g_assert_cmphex(qtest_readl(s, base + 0x80), ==, 0);
        qtest_writel(s, base + 0x1000c, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x10014), ==, 0);
        qtest_writel(s, base + 0x10010, 1);
        qtest_clock_step(s, 40);
        g_assert_cmphex(qtest_readl(s, base + 0x10014), ==, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0);
        qtest_writel(s, base + 0x10014, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x10014), ==, 1);
        qtest_writel(s, base + 0x10010, 1U << 31);
        g_assert_cmphex(qtest_readl(s, base + 0x10014), ==, 0);
    }
    i2c_test_init(s, I2C_BASE(1));
    i2c_test_send(s, I2C_BASE(1), 1, 0xe6);
    /* An unconfigured I2C1 address cannot fabricate an ACK. */
    g_assert_cmphex(qtest_readl(s, I2C_BASE(1) + 0x74), ==, 0x30);
    g_assert_cmphex(qtest_readl(s, I2C_BASE(0) + 0x74), ==, 0);
    i2c_test_stop(s, I2C_BASE(1));
    qtest_quit(s);
}

static void test_i2c_request_clear(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t base = I2C_BASE(0);
    uint32_t fifocfg;

    i2c_test_init(s, base);
    qtest_writel(s, base + 0x34, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x80) & 0xf, ==, 1);

    fifocfg = qtest_readl(s, base + 0x28);
    qtest_writel(s, base + 0x28, fifocfg | (1U << 18));
    g_assert_cmphex(qtest_readl(s, base + 0x28), ==, fifocfg);
    g_assert_cmphex(qtest_readl(s, base + 0x80) & 0xf, ==, 0);

    /* Clearing the request does not disable the active packet. */
    qtest_writel(s, base + 0x8000, 0xe8);
    qtest_writel(s, base + 0x8c, 0xf);
    i2c_test_step(s, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x20);
    i2c_test_stop(s, base);
    qtest_quit(s);
}

static void test_i2c_repeated_start_retarget(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t base = I2C_BASE(0);

    i2c_test_init(s, base);
    i2c_test_send(s, base, 1, 0xe8);
    qtest_writel(s, base + 0x14, 1); /* Retain bus ownership. */
    i2c_test_send(s, base, 4, 0x341202ec);
    i2c_test_stop(s, base);

    /*
     * DATAENTRY is consumed least-significant byte first just like the
     * existing expander tests. The two payload bytes are 0x12 and 0x34;
     * i2c_test_read_pair() packs them back in the opposite order.
     */
    g_assert_cmphex(i2c_test_read_pair(s, 0x76, 2), ==, 0x3412);
    qtest_quit(s);
}

static void test_i2c_kernel_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned n = 0; n < 3; n++) {
        uint64_t b = I2C_BASE(n), w = b + 0x10000;

        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_cmphex(qtest_readl(s, b + 8), ==, 0x5705);
        g_assert_cmphex(qtest_readl(s, w + 8), ==, 0xc2c000);
        qtest_writel(s, b + 8, 0);
        qtest_writel(s, w + 8, 0);
        g_assert_cmphex(qtest_readl(s, b + 8), ==, 0x5705);
        g_assert_cmphex(qtest_readl(s, w + 8), ==, 0xc2c000);
        i2c_test_init(s, b);
        qtest_writel(s, w + 0x20, 0x8005000c);
        qtest_writel(s, w + 0x20, 9); /* Run -> Config. */
        qtest_writel(s, w + 0x40, 0x12345678);
        qtest_writel(s, w + 0x60, 3);
        qtest_writel(s, w, 1);
        qtest_writel(s, w + 0xc, 0xf01);
        qtest_writel(s, w + 0xc, 0xf00);
        qtest_writel(s, w + 0x10, 0x80000001);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, w + 0xc), ==, 0xf01);
        g_assert_cmphex(qtest_readl(s, w + 0x10), ==, 1);
        g_assert_cmphex(qtest_readl(s, w + 0x14), ==, 0);
        qtest_writel(s, w, 0);
        qtest_clock_step(s, 39);
        g_assert_cmphex(qtest_readl(s, w + 0x14), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, w + 0xc), ==, 0xf00);
        g_assert_cmphex(qtest_readl(s, w + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(s, w + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x22);
        g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 0xf);
        g_assert_cmphex(qtest_readl(s, b + 0x70), ==, 0x7f);
        g_assert_cmphex(qtest_readl(s, w + 0x20), ==, 0x50001);
        g_assert_cmphex(qtest_readl(s, w + 0x40), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, w + 0x60), ==, 3);

        /* The old status cannot inhibit another reset; STATCLR cannot cancel it. */
        qtest_writel(s, b + 0x18, 0x10001);
        qtest_writel(s, w + 0x10, 1);
        qtest_writel(s, w + 0xc, 0xf01);
        qtest_clock_step(s, 20);
        qtest_writel(s, w + 0x10, 1u << 31);
        g_assert_cmphex(qtest_readl(s, w + 0x10), ==, 1);
        qtest_clock_step(s, 20);
        g_assert_cmphex(qtest_readl(s, w + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 0);

        for (unsigned group = 0; group < 4; group++) {
            qtest_writel(s, b + 0x18, 0x10001);
            qtest_writel(s, 0xf0060114, (3 + group) << 24);
            qtest_writel(s, 0xf00600c0, 2);
            qtest_clock_step(s, 40);
            g_assert_cmphex(qtest_readl(s, w + 0x14), ==,
                            1 | (((1u << (group + 1)) - 1) << 8));
            g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 0);
        }
        qtest_writel(s, w + 0x10, 1u << 31);
        g_assert_cmphex(qtest_readl(s, w + 0x14), ==, 0);
    }
    g_assert_cmphex(qtest_readl(s, 0xf0060104), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0xf00600fc), ==, 0);
    qtest_quit(s);
}

static void test_i2c_reset_group_active(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    uint64_t b = I2C_BASE(0);

    for (unsigned n = 0; n < 3; n++) {
        i2c_test_init(s, I2C_BASE(n));
        qtest_writel(s, I2C_BASE(n) + 0x1000c, n == 1 ? 0x200 : 0x100);
    }
    qtest_writel(s, b + 0x34, 4);
    qtest_writel(s, b + 0x8000, 0xa55a02e8);
    qtest_writel(s, b + 0x8c, 0xf);
    i2c_test_step(s, 3); /* Address, expander register and low output byte. */
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 2);
    qtest_writel(s, 0xf0060114, 3u << 24);
    qtest_writel(s, 0xf00600c0, 2);
    qtest_clock_step(s, 40);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x38), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x80), ==, 0);
    for (unsigned n = 0; n < 3; n++) {
        g_assert_cmphex(qtest_readl(s, I2C_BASE(n) + 0x10014), ==,
                        n == 1 ? 0 : 0x101);
        g_assert_cmphex(qtest_readl(s, I2C_BASE(n) + 0x18), ==,
                        n == 1 ? 0x200f7 : 0);
    }
    i2c_test_step(s, 4);
    i2c_test_init(s, b);
    /* Reset releases the bus without resetting the external expander or
     * committing the unsent final byte. New transactions can then proceed. */
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 2) & 0xffff, ==, 0xff5a);
    qtest_quit(s);
}

static void test_interrupt_priority_migration(const void *opaque)
{
    const char *mode = opaque;
    bool legacy = !strcmp(mode, "legacy");
    const char *machine = legacy ? "tc4z" : mode;
    const char *old = "QTEST_QEMU_BINARY_CPU_MEMORY_OLD";
    uint64_t ir = !strcmp(machine, "tc49") ? 0xf0030000 : 0xf4430000;
    uint64_t src = ir + 0x2000 + 63 * 4;
    uint32_t config = (1U << 23) | (3U << 12);
    g_autofree char *directory = NULL, *path = NULL, *uri = NULL, *args = NULL;
    QTestState *from, *to;

    if (legacy && !g_getenv(old)) {
        g_test_skip("QTEST_QEMU_BINARY_CPU_MEMORY_OLD is required");
        return;
    }
    directory = g_dir_make_tmp("tc4x-irq-priority-XXXXXX", NULL);
    path = g_build_filename(directory, "migration.sock", NULL);
    uri = g_strdup_printf("unix:%s", path);
    args = g_strdup_printf("-machine %s -nic none -global "
                           "%s-soc.watchdog-boot-firmware=off", machine, machine);
    from = qtest_init_ext(legacy ? old : NULL, args, NULL, true);
    to = qtest_initf("%s -incoming defer", args);
    qtest_writel(from, src, config | 61 | (1U << 26));
    qtest_writel(from, src + 4, config | 90 | (1U << 26));
    assert_cpu_irq_priority(from, 3, 90);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    assert_cpu_irq_priority(to, 3, 90);
    qtest_writeb(to, src + 7, 2);
    assert_cpu_irq_priority(to, 3, 61);
    qtest_writeb(to, src + 3, 2);
    assert_cpu_irq_priority(to, 3, 0);
    qtest_writel(to, src, config | 73 | (1U << 26));
    assert_cpu_irq_priority(to, 3, 73);
    qtest_system_reset(to);
    assert_cpu_irq_priority(to, 3, 0);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_i2c_reset_migration(void)
{
    bool legacy = g_getenv("QTEST_TC4Z_I2C_LEGACY") != NULL;

    for (unsigned mode = legacy ? 3 : 0; mode < (legacy ? 4 : 3); mode++) {
        g_autofree char *directory = g_dir_make_tmp("tc4z-i2c-reset-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_TC4Z_I2C_LEGACY" : NULL,
                                         "-machine tc4z", NULL, true);
        QTestState *to = qtest_init("-machine tc4z -incoming defer");
        uint64_t b = I2C_BASE(2), w = b + 0x10000;

        if (legacy) {
            /* Isolate reset migration from the legacy zero-filled APU. */
            qtest_writel(from, w + 0x40, 0x10000003);
            qtest_writel(from, w + 0x48, UINT32_MAX);
            qtest_writel(from, w + 0x4c, 0xff);
            qtest_writel(from, w + 0x50, 0x00ff00ff);
            qtest_writel(from, w + 0x54, 0x00ff00ff);
        }
        i2c_test_init(from, b);
        qtest_writel(from, w + 0xc, 0x800);
        if (mode == 1) {
            qtest_writel(from, w, 1);
        }
        if (!mode || legacy) {
            qtest_writel(from, w + 0xc, 0x801);
            qtest_writel(from, w + 0x10, 1);
        } else {
            qtest_set_irq_in(from, "/machine/soc", "reset-group", 3, 1);
        }
        qtest_clock_step(from, mode >= 2 ? 40 : 20);
        if (mode >= 2) {
            qtest_writel(from, b + 0x18, 0x10001);
        }
        qtest_clock_set(to, qtest_clock_step(from, 1));
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        if (mode < 2) {
            g_assert_cmphex(qtest_readl(to, w + 0x14), ==, 0);
            if (mode == 1) {
                qtest_clock_step(to, 1000);
                g_assert_cmphex(qtest_readl(to, w + 0x14), ==, 0);
                qtest_writel(to, w, 0);
            }
            qtest_clock_step(to, mode ? 39 : 18);
            g_assert_cmphex(qtest_readl(to, w + 0x14), ==, 0);
            qtest_clock_step(to, 1);
            g_assert_cmphex(qtest_readl(to, w + 0x14), ==, mode ? 0x801 : 1);
        } else {
            qtest_clock_step(to, 1000);
            g_assert_cmphex(qtest_readl(to, b + 0x18), ==, 0x10001);
            g_assert_cmphex(qtest_readl(to, w + 0xc), ==, 0x800);
            g_assert_cmphex(qtest_readl(to, w + 0x10), ==, 0);
            g_assert_cmphex(qtest_readl(to, w + 0x14), ==, legacy ? 1 : 0x801);
        }
        qtest_writel(to, w + 0x10, 1u << 31);
        if (mode && !legacy) {
            qtest_set_irq_in(to, "/machine/soc", "reset-group", 3, 1);
            qtest_clock_step(to, 40);
            g_assert_cmphex(qtest_readl(to, w + 0x14), ==, 0);
            qtest_set_irq_in(to, "/machine/soc", "reset-group", 3, 0);
            qtest_set_irq_in(to, "/machine/soc", "reset-group", 3, 1);
            qtest_clock_step(to, 40);
            g_assert_cmphex(qtest_readl(to, w + 0x14), ==, 0x801);
        } else if (legacy) {
            qtest_writel(to, w + 0xc, 0x801);
            qtest_writel(to, w + 0x10, 1);
            qtest_clock_step(to, 40);
            g_assert_cmphex(qtest_readl(to, w + 0x14), ==, 1);
            g_assert_cmphex(qtest_readl(to, b + 0x18), ==, 0);
        }
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

#define GETH_MAC 0xF9010000ULL
#define GETH_CH(n) (0xF901F100ULL + (n) * 0x80)
#define GETH_TX_RING 0xB0401000U
#define GETH_RX_RING 0xB0402000U
#define GETH_TX_BUFFER 0xB0403000U
#define GETH_RX_BUFFER 0xB0404000U

static void geth_test_config(QTestState *s, bool loopback, unsigned rx_channel)
{
    uint32_t ccu = qtest_readl(s, 0xF0064414);
    /* Boot firmware normally grants GETH's eight channel masters LMU writes. */
    for (unsigned bank = 0; bank < 6; bank++) {
        uint64_t cfg = 0xfb000000ULL + bank * 0x10000;
        qtest_writel(s, cfg + 0x70, 0);
        qtest_writel(s, cfg + 0x304, qtest_readl(s, cfg + 0x304) | 0x00ff0000);
    }
    qtest_writel(s, 0xF0064414, (ccu & ~15U) | 1);
    qtest_writel(s, 0xF9000000, 0);
    qtest_writel(s, 0xF9000018, 1);
    qtest_writel(s, GETH_MAC, 1);
    qtest_writel(s, GETH_MAC + 4, 5 | (loopback ? 0x400 : 0));
    qtest_writel(s, GETH_MAC + 8, 1);
    qtest_writel(s, GETH_MAC + 0xa0, 2);
    qtest_writel(s, GETH_MAC + 0x1030, rx_channel);
    qtest_writel(s, GETH_MAC + 0x1100, 8);
    qtest_writel(s, GETH_MAC + 0xe00c, 0x0100ff00);
    qtest_writel(s, GETH_MAC + 0xe014, 0x76543210);
    qtest_writel(s, GETH_CH(0) + 0x14, GETH_TX_RING);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING);
    qtest_writel(s, GETH_CH(0) + 0x30, 3);
    qtest_writel(s, GETH_CH(0) + 4, 1);
    qtest_writel(s, GETH_CH(rx_channel) + 0x1c, GETH_RX_RING);
    qtest_writel(s, GETH_CH(rx_channel) + 0x2c, GETH_RX_RING + 48);
    qtest_writel(s, GETH_CH(rx_channel) + 0x34, 3);
    qtest_writel(s, GETH_CH(rx_channel) + 8, 0x801); /* 1024 bytes */
    qtest_writel(s, GETH_CH(0) + 0x38, 0xf3c7);
    qtest_writel(s, GETH_CH(rx_channel) + 0x38,
                  qtest_readl(s, GETH_CH(rx_channel) + 0x38) | 0xc0c0);
}

static void geth_test_desc(QTestState *s, uint32_t addr,
                           uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3)
{
    qtest_writel(s, addr, d0);
    qtest_writel(s, addr + 4, d1);
    qtest_writel(s, addr + 8, d2);
    qtest_writel(s, addr + 12, d3);
}

static void geth_test_packet(uint8_t packet[64])
{
    for (unsigned i = 0; i < 64; i++) {
        packet[i] = i;
    }
    memset(packet, 0xff, 6);
    packet[12] = 0x81;
    packet[13] = 0;
    packet[14] = 0;
    packet[15] = 100;
    packet[16] = 8;
    packet[17] = 0;
}

static void test_geth_loopback(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    uint8_t packet[64], received[64];
    geth_test_packet(packet);
    geth_test_config(s, true, 1);
    qtest_writel(s, 0xF4432AC8, 0x440);
    qtest_writel(s, 0xF4432AEC, 0x441); /* RX1 has a separate service request. */
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, GETH_RX_RING, GETH_RX_BUFFER, 0, 0, 0xc0000000);
    /* Real MCAL ring: context, then two-buffer normal TX descriptor. */
    geth_test_desc(s, GETH_TX_RING, 0, 0, 0, 0xc0000000);
    geth_test_desc(s, GETH_TX_RING + 16, GETH_TX_BUFFER,
                  GETH_TX_BUFFER + 32, 0x80200020, 0xb0000040);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 32);
    g_assert_true(qtest_readl(s, GETH_TX_RING + 28) & 0x80000000);
    qtest_clock_step(s, 10000);
    qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
    g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 12), ==, 0x40000000);
    g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 28), ==, 0x30000040);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 12), ==, 0x30090040);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x44), ==, GETH_TX_RING + 32);
    g_assert_cmphex(qtest_readl(s, GETH_CH(1) + 0x4c), ==, GETH_RX_RING + 16);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x60), ==, 0x8001);
    g_assert_cmphex(qtest_readl(s, GETH_CH(1) + 0x60), ==, 0x8040);
    g_assert_true(qtest_readl(s, 0xF4432AC8) & (1U << 24));
    g_assert_true(qtest_readl(s, 0xF4432AEC) & (1U << 24));
    qtest_writel(s, GETH_CH(0) + 0x60, 0x8001);
    qtest_writel(s, GETH_CH(1) + 0x60, 0x8040);
    g_assert_cmphex(qtest_readl(s, 0xF901F008), ==, 0);
    qtest_writel(s, 0xF4432AC8, 0x02000440);
    qtest_writel(s, 0xF4432AEC, 0x02000441);
    /* The next packet spans two TX descriptors and wraps to the ring base. */
    geth_test_desc(s, GETH_RX_RING + 16, GETH_RX_BUFFER, 0, 0, 0xc0000000);
    geth_test_desc(s, GETH_TX_RING + 32, GETH_TX_BUFFER, 0, 32, 0xa0000040);
    geth_test_desc(s, GETH_TX_RING + 48, GETH_TX_BUFFER + 32, 0,
                  0x80000020, 0x90000000);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x44), ==, GETH_TX_RING);
    g_assert_true(qtest_readl(s, 0xF4432AC8) & (1U << 24));
    g_assert_true(qtest_readl(s, 0xF4432AEC) & (1U << 24));
    g_assert_false(qtest_readl(s, 0xF4432AC8) & (1U << 28));
    qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
    qtest_quit(s);
}

static void test_geth_dma_errors(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    uint8_t packet[64];
    uint32_t ccu;
    geth_test_packet(packet);
    geth_test_config(s, true, 0);
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, GETH_TX_RING, GETH_TX_BUFFER, 0, 0x80000040, 0xb0000040);
    geth_test_desc(s, GETH_RX_RING, GETH_RX_BUFFER, 0, 0, 0); /* CPU owns RX */
    ccu = qtest_readl(s, 0xF0064414);
    qtest_writel(s, 0xF0064414, ccu & ~15U);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 12), ==, 0xb0000040);
    qtest_writel(s, 0xF0064414, ccu);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 12), ==, 0);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x60), ==, 0xc081);
    /* MMIO source must report a bus error and leave OWN with the DMA. */
    qtest_writel(s, GETH_CH(0) + 0x60, 0xffff);
    geth_test_desc(s, GETH_TX_RING + 16, 0xF9000000, 0, 0x80000040, 0xb0000040);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 32);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x60), ==, 0x5000);
    g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 28), ==, 0xb0000040);
    /* SWR cancels both a suspended packet and any partially assembled frame. */
    qtest_writel(s, 0xF901F000, 1);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x44), ==, 0);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x60), ==, 0);
    qtest_quit(s);
}

static void test_geth_checksum_irq(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    uint8_t packet[64] = {
        255, 255, 255, 255, 255, 255, 2, 0x51, 0x52, 0, 0, 0x42,
        0x81, 0, 0, 100, 8, 0,
        0x45, 0, 0, 46, 0, 1, 0, 0, 64, 17, 0, 0,
        192, 168, 100, 66, 192, 168, 100, 100,
        0x1c, 0xe8, 0x1c, 0xf2, 0, 26, 0, 0,
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17,
    };
    uint8_t received[64];
    geth_test_config(s, true, 0);
    qtest_writel(s, GETH_CH(0) + 0x38, 0);
    qtest_writel(s, 0xF4432AC8, 0x440);
    qtest_writel(s, 0xF4432AE8, 0x441);
    qtest_writel(s, 0xF4432B18, 0x442);
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, GETH_RX_RING, GETH_RX_BUFFER, 0, 0, 0xc0000000);
    geth_test_desc(s, GETH_TX_RING, GETH_TX_BUFFER, 0, 0x80000040, 0xb0030040);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
    qtest_clock_step(s, 10000);
    qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
    /* Fixed IPv4 and UDP checksum vectors, including VLAN and pseudo-header. */
    packet[28] = 0x30;
    packet[29] = 0xc7;
    packet[44] = 0x33;
    packet[45] = 0x97;
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x60), ==, 0x41);
    /* IOC signals TX0/RX0 even with the common interrupt masks disabled. */
    g_assert_true(qtest_readl(s, 0xF4432AC8) & (1U << 24));
    g_assert_true(qtest_readl(s, 0xF4432AE8) & (1U << 24));
    g_assert_false(qtest_readl(s, 0xF4432B18) & (1U << 24));
    qtest_quit(s);
}

static void test_geth_rx_prefetch(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    uint8_t packet[64], received[64];
    geth_test_packet(packet);
    geth_test_config(s, true, 0);
    for (unsigned i = 0; i < 4; i++) {
        geth_test_desc(s, GETH_RX_RING + i * 16,
                      GETH_RX_BUFFER + i * 128, 0, 0, 0xc0000000);
    }
    for (unsigned sequence = 0; sequence < 32; sequence++) {
        unsigned slot = sequence % 4, next = (slot + 1) % 4;
        packet[63] = sequence;
        qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
        geth_test_desc(s, GETH_TX_RING + slot * 16, GETH_TX_BUFFER, 0,
                      0x80000040, 0xb0000040);
        qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + next * 16);
        qtest_clock_step(s, 1000);
        qtest_memread(s, GETH_RX_BUFFER + slot * 128,
                      received, sizeof(received));
        g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
        g_assert_false(qtest_readl(s, GETH_RX_RING + slot * 16 + 12) &
                       (1U << 31));
        /*
         * MCAL recycles a completed descriptor then publishes its successor.
         * Fetch and data-transfer cursors differ while descriptors are cached.
         */
        geth_test_desc(s, GETH_RX_RING + slot * 16,
                      GETH_RX_BUFFER + slot * 128, 0, 0, 0xc0000000);
        qtest_writel(s, GETH_CH(0) + 0x2c, GETH_RX_RING + next * 16);
        g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x4c), ==,
                        GETH_RX_RING + next * 16);
        g_assert_false(qtest_readl(s, GETH_CH(0) + 0x60) & 0x80);
    }
    qtest_quit(s);
}

static void test_geth_rx_prefetch_recycle(void)
{
    static const struct {
        unsigned ring_size;
        bool timestamp;
    } cases[] = {
        { 2, true }, { 8, true }, { 16, true },
        { 4, false }, { 16, false }, { 32, true },
    };
    const uint32_t new_buffer = 0xb0418000;

    for (unsigned c = 0; c < ARRAY_SIZE(cases); c++) {
        QTestState *s = qtest_init("-machine tc4z -nic none");
        unsigned ring_size = cases[c].ring_size;
        unsigned packets = ring_size / (cases[c].timestamp ? 2 : 1);
        uint8_t packet[64], first[64], received[64];

        g_test_message("RX ring=%u timestamp=%d", ring_size, cases[c].timestamp);
        geth_test_packet(packet);
        geth_test_config(s, true, 1);
        qtest_writel(s, GETH_CH(1) + 8, 0);
        qtest_writel(s, GETH_CH(1) + 0x1c, GETH_RX_RING);
        qtest_writel(s, GETH_CH(1) + 0x34, ring_size - 1);
        qtest_writel(s, GETH_CH(1) + 0x2c, GETH_RX_RING + ring_size * 16);
        qtest_writel(s, GETH_CH(0) + 0x30, 0);
        qtest_writel(s, GETH_MAC + 0xd00, cases[c].timestamp ? 0x101 : 0);
        for (unsigned i = 0; i < ring_size; i++) {
            geth_test_desc(s, GETH_RX_RING + i * 16,
                          GETH_RX_BUFFER + i * 256, 0, 0, 0xc0000000);
        }
        qtest_writel(s, GETH_CH(1) + 8, 0x801);
        for (unsigned i = 0; i < packets; i++) {
            packet[63] = i;
            qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
            geth_test_desc(s, GETH_TX_RING, GETH_TX_BUFFER, 0,
                          0x80000040, 0xb0000040);
            qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
            qtest_clock_step(s, 10000);
            g_assert_false(qtest_readl(s, GETH_TX_RING + 12) & (1U << 31));
        }
        qtest_memread(s, GETH_RX_BUFFER, first, sizeof(first));
        packet[63] = 0;
        g_assert_cmpmem(first, sizeof(first), packet, sizeof(packet));
        for (unsigned i = 0; i < ring_size; i++) {
            g_assert_false(qtest_readl(s, GETH_RX_RING + i * 16 + 12) &
                           (1U << 31));
        }

        /* Return the same ring slots with a new CPU-selected data buffer.
         * A stale prefetched copy must not overwrite the old CPU buffer. */
        memset(received, 0xa5, sizeof(received));
        qtest_memwrite(s, new_buffer, received, sizeof(received));
        geth_test_desc(s, GETH_RX_RING, new_buffer, 0, 0, 0xc0000000);
        if (cases[c].timestamp) {
            geth_test_desc(s, GETH_RX_RING + 16,
                          GETH_RX_BUFFER + 256, 0, 0, 0xc0000000);
        }
        qtest_writel(s, GETH_CH(1) + 0x2c, GETH_RX_RING + ring_size * 16);
        packet[63] = packets;
        qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
        geth_test_desc(s, GETH_TX_RING, GETH_TX_BUFFER, 0,
                      0x80000040, 0xb0000040);
        qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
        qtest_clock_step(s, 10000);
        qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
        g_assert_cmpmem(received, sizeof(received), first, sizeof(first));
        qtest_memread(s, new_buffer, received, sizeof(received));
        g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
        qtest_quit(s);
    }
}

static QTestState *geth_fifo_test_init(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                             "-global tc4z-soc.watchdog-boot-firmware=off");

    geth_test_config(s, true, 1);
    /* Empty ring; packets must wait in the configured 256-byte RX queue. */
    qtest_writel(s, GETH_CH(1) + 0x2c, GETH_RX_RING);
    qtest_writel(s, GETH_MAC + 0x1140, 0x20);
    return s;
}

static void geth_fifo_packet(uint8_t packet[64], unsigned sequence)
{
    geth_test_packet(packet);
    packet[62] = sequence >> 8;
    packet[63] = sequence;
}

static void geth_fifo_send(QTestState *s, unsigned sequence)
{
    uint8_t packet[64];
    uint32_t current = qtest_readl(s, GETH_CH(0) + 0x44);
    unsigned slot = (current - GETH_TX_RING) / 16;

    g_assert_cmpuint(slot, <, 4);
    geth_fifo_packet(packet, sequence);
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, current, GETH_TX_BUFFER, 0, 0x80000040, 0xb0000040);
    qtest_writel(s, GETH_CH(0) + 0x24,
                 GETH_TX_RING + ((slot + 1) % 4) * 16);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, current + 12), ==, 0x30000040);
}

static unsigned geth_fifo_offer(QTestState *s, unsigned count)
{
    uint32_t current = qtest_readl(s, GETH_CH(1) + 0x4c);
    unsigned first = (current - GETH_RX_RING) / 16;

    g_assert_cmpuint(count, >, 0);
    g_assert_cmpuint(count, <, 4);
    g_assert_cmpuint(first, <, 4);
    for (unsigned i = 0; i < count; i++) {
        unsigned slot = (first + i) % 4;
        geth_test_desc(s, GETH_RX_RING + slot * 16,
                      GETH_RX_BUFFER + slot * 128, 0, 0, 0xc0000000);
    }
    qtest_writel(s, GETH_CH(1) + 0x2c,
                 GETH_RX_RING + ((first + count) % 4) * 16);
    return first;
}

static void geth_fifo_check(QTestState *s, unsigned slot, unsigned sequence)
{
    uint8_t expected[64], received[64];

    geth_fifo_packet(expected, sequence);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + slot * 16 + 12),
                    ==, 0x30090040);
    qtest_memread(s, GETH_RX_BUFFER + slot * 128, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), expected, sizeof(expected));
}

static void test_geth_rx_fifo_retention(void)
{
    for (unsigned rpf = 0; rpf < 2; rpf++) {
        QTestState *s = geth_fifo_test_init();
        unsigned slot;

        qtest_writel(s, GETH_CH(1) + 8, 0x801 | (rpf << 31));
        geth_fifo_send(s, 1);
        g_assert_cmphex(qtest_readl(s, GETH_CH(1) + 0x4c), ==, GETH_RX_RING);
        g_assert_true(qtest_readl(s, GETH_CH(1) + 0x60) & 0x80);
        qtest_clock_step(s, 1000000);
        slot = geth_fifo_offer(s, 1);
        qtest_clock_step(s, 1000);
        if (rpf) {
            /* RPF explicitly drops the frame when RX is suspended. */
            g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 12), ==, 0xc0000000);
            geth_fifo_send(s, 2);
            geth_fifo_check(s, slot, 2);
        } else {
            /* No additional network arrival is needed to deliver the old frame. */
            geth_fifo_check(s, slot, 1);
        }
        qtest_quit(s);
    }
}

static void test_geth_rx_fifo_capacity(void)
{
    QTestState *s = geth_fifo_test_init();
    unsigned slot;

    /* Four 64-byte frames plus FCS exceed 256 bytes; only the newest drops. */
    for (unsigned i = 1; i <= 4; i++) {
        geth_fifo_send(s, i);
    }
    slot = geth_fifo_offer(s, 3);
    qtest_clock_step(s, 1000);
    for (unsigned i = 0; i < 3; i++) {
        geth_fifo_check(s, (slot + i) % 4, i + 1);
    }
    slot = geth_fifo_offer(s, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + slot * 16 + 12),
                    ==, 0xc0000000);
    geth_fifo_send(s, 5);
    geth_fifo_check(s, slot, 5);
    qtest_quit(s);
}

static void test_geth_rx_fifo_wrap(void)
{
    QTestState *s = geth_fifo_test_init();

    /* Wrap both byte storage and packet metadata with distinct payloads. */
    for (unsigned i = 0; i < 600; i++) {
        unsigned slot;

        geth_fifo_send(s, i);
        slot = geth_fifo_offer(s, 1);
        qtest_clock_step(s, 1000);
        geth_fifo_check(s, slot, i);
    }
    qtest_quit(s);
}

static void test_geth_rx_fifo_timestamp(void)
{
    QTestState *s = geth_fifo_test_init();
    uint8_t expected[64], received[64];

    /* Freeze the timestamp counter; timestamp this arrival at 42 seconds. */
    qtest_writel(s, GETH_MAC + 0xd04, 0);
    qtest_writel(s, GETH_MAC + 0xd10, 42);
    qtest_writel(s, GETH_MAC + 0xd14, 123);
    qtest_writel(s, GETH_MAC + 0xd00, 0x305);
    qtest_clock_step(s, 1000);
    geth_fifo_send(s, 7);
    qtest_writel(s, GETH_MAC + 0xd10, 43);
    qtest_writel(s, GETH_MAC + 0xd14, 456);
    qtest_writel(s, GETH_MAC + 0xd00, 0x305);
    qtest_clock_step(s, 1000);
    /* Later MAC settings must not change a packet already received. */
    qtest_writel(s, GETH_MAC + 0xd00, 0);
    qtest_writel(s, GETH_MAC + 4, 0x401);
    geth_fifo_offer(s, 2);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 12), ==, 0x38090040);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 28), ==, 0x40000010);
    g_assert_cmpuint(qtest_readl(s, GETH_RX_RING + 16), ==, 123);
    g_assert_cmpuint(qtest_readl(s, GETH_RX_RING + 20), ==, 42);
    geth_fifo_packet(expected, 7);
    qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), expected, sizeof(expected));
    qtest_quit(s);
}

static void test_geth_rx_fifo_gate_reset(void)
{
    for (unsigned mode = 0; mode < 4; mode++) {
        QTestState *s = geth_fifo_test_init();
        uint32_t ccu = qtest_readl(s, 0xf0064414);

        geth_fifo_send(s, 8);
        if (mode == 0) {
            qtest_writel(s, 0xf0064414, ccu & ~15U);
        } else if (mode == 1) {
            qtest_writel(s, GETH_MAC + 0xa0, 0);
        } else if (mode == 2) {
            qtest_writel(s, GETH_MAC + 0xf000, 1);
        } else {
            qtest_writel(s, 0xf900000c, 0xf01);
            qtest_writel(s, 0xf9000010, 1);
        }
        qtest_clock_step(s, 1000);
        if (mode >= 2) {
            geth_test_config(s, true, 1);
            qtest_writel(s, GETH_CH(1) + 0x2c, GETH_RX_RING);
        }
        geth_fifo_offer(s, 1);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 12), ==, 0xc0000000);
        if (mode == 0) {
            qtest_writel(s, 0xf0064414, ccu);
        } else if (mode == 1) {
            qtest_writel(s, GETH_MAC + 0xa0, 2);
        } else {
            geth_fifo_send(s, 9);
        }
        qtest_clock_step(s, 1000);
        geth_fifo_check(s, 0, mode >= 2 ? 9 : 8);
        qtest_quit(s);
    }
}

static void test_geth_rx_fifo_migration(void)
{
    for (unsigned pending = 0; pending < 2; pending++) {
        g_autofree char *dir = g_dir_make_tmp("tc4z-geth-fifo-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = geth_fifo_test_init();
        QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                                   "-global tc4z-soc.watchdog-boot-firmware=off");

        geth_fifo_send(from, 10);
        geth_fifo_send(from, 11);
        if (pending) {
            geth_fifo_offer(from, 2);
        }
        qtest_clock_set(to, qtest_clock_step(from, 1));
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        if (!pending) {
            geth_fifo_offer(to, 2);
        }
        qtest_clock_step(to, 1000);
        geth_fifo_check(to, 0, 10);
        geth_fifo_check(to, 1, 11);
        qtest_quit(from);
        qtest_quit(to);
        g_unlink(path);
        g_rmdir(dir);
    }
}

static void test_geth_rx_fifo_rpf_resume(void)
{
    for (unsigned rpf = 0; rpf < 2; rpf++) {
        QTestState *s = geth_fifo_test_init();

        geth_fifo_send(s, 12);
        geth_fifo_send(s, 13);
        geth_fifo_offer(s, 3);
        qtest_writel(s, GETH_CH(1) + 8, 0x801 | (rpf << 31));
        /* TX arrives before this same DMA event drains the remaining FIFO. */
        geth_fifo_send(s, 14);
        for (unsigned i = 0; i < 3; i++) {
            geth_fifo_check(s, i, 12 + i);
        }
        qtest_quit(s);
    }
}

static void test_geth_dma_paused_deadline(void)
{
    QTestState *s = geth_fifo_test_init();
    uint8_t packet[64], received[64];

    geth_fifo_offer(s, 1);
    geth_test_packet(packet);
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, GETH_TX_RING, 0, 0, 0, 0xc0000000);
    geth_test_desc(s, GETH_TX_RING + 16, GETH_TX_BUFFER, 0,
                  0x80000040, 0xb0000040);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 32);
    qtest_qmp_assert_success(s, "{ 'execute': 'stop' }");
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 12), ==, 0xc0000000);
    /* Debugger MMIO must respect the disabled virtual timer queue. */
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x44), ==, GETH_TX_RING);
    g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 12), ==, 0xc0000000);
    qtest_qmp_assert_success(s, "{ 'execute': 'cont' }");
    /* No clock_step: both descriptors were due before the resume. */
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x44), ==, GETH_TX_RING + 32);
    g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 28), ==, 0x30000040);
    qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
    qtest_quit(s);
}

static void test_geth_timestamp(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    uint8_t packet[64];
    uint32_t before, ccu;
    geth_test_packet(packet);
    geth_test_config(s, true, 0);
    /* 100 MHz * 10 ns, coarse mode, decimal rollover. */
    qtest_writel(s, GETH_MAC + 0xd04, 10U << 16);
    qtest_writel(s, GETH_MAC + 0xd10, 42);
    qtest_writel(s, GETH_MAC + 0xd14, 0);
    qtest_writel(s, GETH_MAC + 0xd00, 0x305);
    g_assert_true(qtest_readl(s, GETH_MAC + 0xd00) & 4);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, GETH_MAC + 0xd00), ==, 0x301);
    g_assert_cmpuint(qtest_readl(s, GETH_MAC + 0xd08), ==, 42);
    before = qtest_readl(s, GETH_MAC + 0xd0c);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, GETH_MAC + 0xd0c) - before, ==, 1000);
    ccu = qtest_readl(s, 0xF0064414);
    qtest_writel(s, 0xF0064414, ccu & ~15U);
    before = qtest_readl(s, GETH_MAC + 0xd0c);
    qtest_clock_step(s, 100000);
    g_assert_cmpuint(qtest_readl(s, GETH_MAC + 0xd0c), ==, before);
    qtest_writel(s, 0xF0064414, ccu);
    geth_test_desc(s, GETH_RX_RING, GETH_RX_BUFFER, 0, 0, 0xc0000000);
    geth_test_desc(s, GETH_RX_RING + 16, 0, 0, 0, 0xc0000000);
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, GETH_TX_RING, GETH_TX_BUFFER, 0, 0x80000040, 0xb0000040);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 12), ==, 0x38090040);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 28), ==, 0x40000010);
    g_assert_cmpuint(qtest_readl(s, GETH_RX_RING + 20), ==, 42);
    g_assert_cmpuint(qtest_readl(s, GETH_RX_RING + 16), >, before);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x4c), ==, GETH_RX_RING + 32);
    /* Fine update: a half-scale addend halves the coarse increment rate. */
    qtest_writel(s, GETH_MAC + 0xd18, 0x80000000);
    qtest_writel(s, GETH_MAC + 0xd00, 0x323);
    qtest_clock_step(s, 1000);
    before = qtest_readl(s, GETH_MAC + 0xd0c);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, GETH_MAC + 0xd0c) - before, ==, 500);
    /* Manual example: subtract 2.000000001 s, preserving the higher word. */
    qtest_writel(s, GETH_MAC + 0xd04, 0);
    qtest_writel(s, GETH_MAC + 0xd1c, 7);
    qtest_writel(s, GETH_MAC + 0xd10, 2);
    qtest_writel(s, GETH_MAC + 0xd14, 1);
    qtest_writel(s, GETH_MAC + 0xd00, 0x305);
    qtest_clock_step(s, 1000);
    qtest_writel(s, GETH_MAC + 0xd10, 0xfffffffe);
    qtest_writel(s, GETH_MAC + 0xd14, 0xbb9ac9ff);
    qtest_writel(s, GETH_MAC + 0xd00, 0x309);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, GETH_MAC + 0xd08), ==, 0);
    g_assert_cmpuint(qtest_readl(s, GETH_MAC + 0xd0c), ==, 0);
    g_assert_cmpuint(qtest_readl(s, GETH_MAC + 0xd1c), ==, 7);
    qtest_quit(s);
}

#ifndef _WIN32
static void geth_socket_send(int fd, const uint8_t *packet, size_t size)
{
    uint32_t length = htonl(size);

    g_assert_cmpint(send(fd, &length, sizeof(length), 0), ==, sizeof(length));
    g_assert_cmpint(send(fd, packet, size, 0), ==, size);
}

static void geth_socket_wait_rx(QTestState *s, uint64_t descriptor,
                                unsigned limit)
{
    for (unsigned i = 0; i < limit; i++) {
        if (!(qtest_readl(s, descriptor + 12) & 0x80000000)) {
            return;
        }
        qtest_clock_step(s, 10000);
    }
    g_assert_false(qtest_readl(s, descriptor + 12) & 0x80000000);
}

static void test_geth_socket(void)
{
    int sockets[2];
    uint8_t packet[64], received[64];
    uint32_t length;
    GPollFD pfd;
    QTestState *s;

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    s = qtest_initf("-machine tc4z -nic socket,fd=%d,model=tc4x-geth "
                    "-global tc4z-soc.watchdog-boot-firmware=off",
                    sockets[1]);
    close(sockets[1]);
    geth_test_packet(packet);
    geth_test_config(s, false, 0);
    /* Use enough descriptors for two outstanding completions plus the gate. */
    qtest_writel(s, GETH_CH(0) + 8, 0);
    qtest_writel(s, GETH_CH(0) + 0x34, 7);
    qtest_writel(s, GETH_CH(0) + 0x1c, GETH_RX_RING);
    qtest_writel(s, GETH_CH(0) + 0x2c, GETH_RX_RING + 8 * 16);
    qtest_writel(s, GETH_CH(0) + 8, 0x801);
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, GETH_TX_RING, GETH_TX_BUFFER, 0, 0x80000040, 0xb0000040);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
    qtest_clock_step(s, 1000);
    pfd.fd = sockets[0];
    pfd.events = G_IO_IN;
    g_assert_cmpint(g_poll(&pfd, 1, 2000), ==, 1);
    g_assert_cmpint(recv(sockets[0], &length, sizeof(length), MSG_WAITALL),
                    ==, sizeof(length));
    g_assert_cmpuint(ntohl(length), ==, sizeof(packet));
    g_assert_cmpint(g_poll(&pfd, 1, 2000), ==, 1);
    g_assert_cmpint(recv(sockets[0], received, sizeof(received), MSG_WAITALL),
                    ==, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));

    geth_test_desc(s, GETH_RX_RING, GETH_RX_BUFFER, 0, 0, 0xc0000000);
    packet[30] ^= 0xff;
    geth_socket_send(sockets[0], packet, sizeof(packet));
    geth_socket_wait_rx(s, GETH_RX_RING, 200);
    g_assert_true(qtest_readl(s, GETH_CH(0) + 0x60) & 0x40);
    qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));

    /*
     * A completion interrupt pauses the backend until the guest consumes the
     * status. If the guest never acknowledges it, the bounded recovery timer
     * must resume the next frame instead of leaving the network queue parked.
     */
    geth_test_desc(s, GETH_RX_RING + 16, GETH_RX_BUFFER + 128,
                   0, 0, 0xc0000000);
    packet[31] = 0x22;
    geth_socket_send(sockets[0], packet, sizeof(packet));
    qtest_clock_step(s, 1000000);
    g_assert_true(qtest_readl(s, GETH_RX_RING + 28) & 0x80000000);
    /* Cross the first 20 ms service deadline, but not the next one. */
    qtest_clock_step(s, 20000000);
    geth_socket_wait_rx(s, GETH_RX_RING + 16, 200);
    qtest_memread(s, GETH_RX_BUFFER + 128, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));

    /* A normal status write releases the queue sooner than the fallback. */
    geth_test_desc(s, GETH_RX_RING + 32, GETH_RX_BUFFER + 256,
                   0, 0, 0xc0000000);
    packet[31] = 0x33;
    geth_socket_send(sockets[0], packet, sizeof(packet));
    qtest_clock_step(s, 1000000);
    g_assert_true(qtest_readl(s, GETH_RX_RING + 44) & 0x80000000);
    qtest_writel(s, GETH_CH(0) + 0x60, 0x40);
    qtest_clock_step(s, 1000);
    /*
     * A status acknowledgement starts a short receiver recovery interval.
     * Keep the already queued third frame parked during that interval; a
     * fast acknowledgement must not collapse it back into host backlog.
     */
    qtest_clock_step(s, 200000);
    g_assert_true(qtest_readl(s, GETH_RX_RING + 44) & 0x80000000);
    qtest_clock_step(s, 100000);
    /* Stay below the 20 ms fallback: success must come from the status ack. */
    geth_socket_wait_rx(s, GETH_RX_RING + 32, 200);
    qtest_memread(s, GETH_RX_BUFFER + 256, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));

    close(sockets[0]);
    qtest_quit(s);
}
#endif

static void test_geth_kernel_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = 0xf9000000;
    uint8_t packet[64], received[64];

    geth_test_config(s, true, 1);
    qtest_writel(s, b + 0x24, 0x8009000b);
    qtest_writel(s, b + 0x194, 0x00ff00ff);
    qtest_writel(s, b, 1);
    qtest_writel(s, b + 0xc, 0xf01);
    qtest_writel(s, b + 0xc, 0xf00);
    qtest_writel(s, b + 0x10, 0x80000001);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf01);
    g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
    qtest_writel(s, b, 0);
    qtest_clock_step(s, 39);
    g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf00);
    g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0x90003);
    g_assert_cmphex(qtest_readl(s, b + 0x194), ==, 0x00ff00ff);
    g_assert_cmphex(qtest_readl(s, GETH_MAC), ==, 0);

    /* Old status must not suppress a new reset or permit queued DMA to run. */
    geth_test_packet(packet);
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, GETH_RX_RING, GETH_RX_BUFFER, 0, 0, 0xc0000000);
    geth_test_desc(s, GETH_TX_RING, GETH_TX_BUFFER, 0, 0x80000040, 0xb0000040);
    geth_test_config(s, true, 1);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
    qtest_writel(s, b + 0x10, 1);
    qtest_writel(s, b + 0xc, 0xf01);
    qtest_clock_step(s, 20);
    qtest_writel(s, b + 0x10, 1u << 31);
    g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 1);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 12), ==, 0xb0000040);
    g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 12), ==, 0xc0000000);
    g_assert_cmphex(qtest_readl(s, GETH_CH(0) + 0x60), ==, 0);
    g_assert_cmphex(qtest_readl(s, GETH_CH(1) + 0x60), ==, 0);
    g_assert_cmphex(qtest_readl(s, GETH_RX_BUFFER), ==, 0);
    geth_test_config(s, true, 1);
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
    qtest_clock_step(s, 1000);
    qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));

    /* A core-only SWR does not complete a single-sided KRST request. */
    qtest_writel(s, b + 0x10, 1u << 31);
    qtest_writel(s, b + 0xc, 0xf01);
    qtest_writel(s, GETH_MAC + 0xf000, 1);
    qtest_clock_step(s, 40);
    g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf01);
    qtest_writel(s, b + 0x10, 0x80000001);
    qtest_clock_step(s, 40);
    g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf00);
    qtest_quit(s);
}

static void test_geth_reset_migration(void)
{
    bool legacy = g_getenv("QTEST_TC4Z_GETH_LEGACY") != NULL;

    for (unsigned mode = legacy ? 2 : 0; mode < 3; mode++) {
        g_autofree char *directory = g_dir_make_tmp("tc4z-geth-reset-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_TC4Z_GETH_LEGACY" : NULL,
                                         "-machine tc4z -nic none", NULL, true);
        QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer");
        const uint64_t b = 0xf9000000;

        geth_test_config(from, true, 1);
        if (mode == 1) {
            qtest_writel(from, b, 1);
        }
        qtest_writel(from, b + 0xc, 0xf01);
        qtest_writel(from, b + 0x10, 1);
        qtest_clock_step(from, mode == 2 ? 40 : 20);
        if (mode == 2) {
            qtest_writel(from, GETH_MAC + 0xb4, 0x1001);
        }
        qtest_clock_set(to, qtest_clock_step(from, 1));
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        if (mode < 2) {
            g_assert_cmphex(qtest_readl(to, b + 0x14), ==, 0);
            if (mode == 1) {
                qtest_clock_step(to, 1000);
                g_assert_cmphex(qtest_readl(to, b + 0x14), ==, 0);
                qtest_writel(to, b, 0);
            }
            qtest_clock_step(to, mode ? 39 : 18);
            g_assert_cmphex(qtest_readl(to, b + 0x14), ==, 0);
            qtest_clock_step(to, 1);
        } else {
            qtest_clock_step(to, 1000);
            g_assert_cmphex(qtest_readl(to, GETH_MAC + 0xb4), ==, 0x1001);
        }
        g_assert_cmphex(qtest_readl(to, b + 0xc), ==, 0xf00);
        g_assert_cmphex(qtest_readl(to, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(to, b + 0x14), ==, 1);
        qtest_writel(to, b + 0xc, 0xf01);
        qtest_writel(to, b + 0x10, 1);
        qtest_clock_step(to, 40);
        g_assert_cmphex(qtest_readl(to, GETH_MAC + 0xb4), ==, 0);
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

static void test_geth_control(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF9000000, dma = 0xF901F000;
    uint32_t ccu = qtest_readl(s, 0xF0064414);
    g_assert_cmphex(qtest_readl(s, base), ==, 3);
    qtest_writel(s, base + 0x24, 0x8009000b);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0x90003);
    qtest_writel(s, base + 0x24, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0x90003);
    qtest_writel(s, base + 0x194, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, base + 0x194), ==, 0x00ff00ff);
    qtest_writel(s, base, 0);
    qtest_writel(s, 0xF0064414, ccu & ~15U);
    qtest_writel(s, dma, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, dma), ==, 1);
    qtest_writel(s, 0xF0064414, (ccu & ~15U) | 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, dma), ==, 0);
    qtest_writel(s, base + 0x18, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 3);
    qtest_writel(s, dma + 4, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, dma + 4), ==, 0x1f1ff4ff);
    qtest_writel(s, base + 0xc, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
    qtest_writel(s, base + 0x10, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 1);
    g_assert_cmphex(qtest_readl(s, dma + 4), ==, 0);
    qtest_writel(s, base + 0x14, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 1);
    qtest_writel(s, base + 0x10, 1U << 31);
    g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
    /* Software reset waits for the module clock and resets the core only. */
    qtest_writel(s, 0xF90100B4, UINT32_MAX);
    qtest_writel(s, base, 1);
    qtest_writel(s, dma, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, dma), ==, 1);
    qtest_writel(s, base, 0);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, dma), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xF90100B4), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x194), ==, 0x00ff00ff);
    qtest_writel(s, 0xF902FFFC, 0x89abcdef);
    g_assert_cmphex(qtest_readl(s, 0xF902FFFC), ==, 0x89abcdef);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0);
    qtest_quit(s);
}

static void test_i2c_expander(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    uint64_t base = I2C_BASE(0);
    i2c_test_init(s, base);
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 2), ==, 0xffff);
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 6), ==, 0xffff);
    i2c_test_send(s, base, 4, 0x341202e8);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x20);
    i2c_test_stop(s, base);
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 2), ==, 0x3412);
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 3), ==, 0x1234);
    g_assert_cmphex(i2c_test_read_pair(s, 0x76, 2), ==, 0xffff);
    g_assert_cmphex(i2c_test_read_pair(s, 0x75, 2), ==, 0xffff);
    /* Drive port 0; port 1 remains input. */
    i2c_test_send(s, base, 4, 0xff0006e8);
    i2c_test_stop(s, base);
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 0), ==, 0xff12);
    i2c_test_send(s, base, 4, 0x800104e8);
    i2c_test_stop(s, base);
    qtest_set_irq_in(s, "/machine/gpio-expander0", NULL, 8, 0);
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 0), ==, 0x7e13);
    /* Polarity affects input reads only, never the output latch. */
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 2), ==, 0x3412);
    qtest_irq_intercept_out_named(s, "/machine/gpio-expander0", "interrupt-n");
    qtest_set_irq_in(s, "/machine/gpio-expander0", NULL, 9, 0);
    g_assert_false(qtest_get_irq(s, 0));
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 0), ==, 0x7c13);
    g_assert_true(qtest_get_irq(s, 0));
    qtest_set_irq_in(s, "/machine/gpio-expander0", "reset-n", 0, 0);
    i2c_test_send(s, base, 1, 0xe8);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x30);
    i2c_test_stop(s, base);
    qtest_set_irq_in(s, "/machine/gpio-expander0", "reset-n", 0, 1);
    g_assert_cmphex(i2c_test_read_pair(s, 0x74, 2), ==, 0xffff);
    qtest_quit(s);
}

static void test_i2c_fifo_irq_clock(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    uint64_t base = I2C_BASE(0);
    uint32_t ccu;
    i2c_test_init(s, base);
    qtest_irq_intercept_out_named(s, "/machine/soc/i2c0", "sysbus-irq");
    qtest_writel(s, base + 0x84, 0);
    qtest_readl(s, base + 0xc000); /* Empty RX FIFO underflow. */
    g_assert_cmphex(qtest_readl(s, base + 0x64), ==, 1);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_writel(s, base + 0x84, 0x3f);
    g_assert_true(qtest_get_irq(s, 1));
    g_assert_true(qtest_readl(s, 0xF44325E4) & (1U << 24));
    qtest_writel(s, base + 0x64, 0); /* Read-only status. */
    g_assert_true(qtest_get_irq(s, 1));
    qtest_writel(s, base + 0x68, 1);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_writel(s, base + 0x34, 1);
    g_assert_true(qtest_get_irq(s, 0));
    qtest_writel(s, base + 0x8000, 0xe6); /* Missing address 0x73. */
    qtest_writel(s, base + 0x8c, 0xf);
    g_assert_false(qtest_get_irq(s, 0));
    ccu = qtest_readl(s, 0xF0064420);
    qtest_writel(s, 0xF0064420, ccu & ~0x0f000000U);
    i2c_test_step(s, 10);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x38), ==, 1);
    qtest_writel(s, 0xF0064420, ccu);
    i2c_test_step(s, 1);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x30);
    g_assert_true(qtest_get_irq(s, 2));
    g_assert_true(qtest_readl(s, 0xF44325E8) & (1U << 24));
    i2c_test_stop(s, base);
    g_assert_false(qtest_get_irq(s, 2));

    /* Eight 32-bit stages. Full RX FIFO stalls a 40-byte read at byte 32. */
    i2c_test_send(s, base, 2, 0x02e8);
    qtest_writel(s, base + 0x2c, 40);
    i2c_test_send(s, base, 1, 0xe9);
    i2c_test_step(s, 40);
    g_assert_cmpuint(qtest_readl(s, base + 0x30), ==, 32);
    g_assert_cmpuint(qtest_readl(s, base + 0x38), ==, 8);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x40);
    g_assert_cmphex(qtest_readl(s, base + 0x64), ==, 0);
    for (unsigned i = 0; i < 10; i++) {
        g_assert_cmphex(qtest_readl(s, base + 0xc000), ==, UINT32_MAX);
        qtest_writel(s, base + 0x8c, 0xf);
        i2c_test_step(s, 4);
    }
    g_assert_cmpuint(qtest_readl(s, base + 0x30), ==, 40);
    g_assert_cmpuint(qtest_readl(s, base + 0x38), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x74), ==, 0x60);
    i2c_test_stop(s, base);
    qtest_writel(s, base + 0x34, 40);
    for (unsigned i = 0; i < 8; i++) {
        qtest_writel(s, base + 0x8000, i ? 0xaaaaaaaa : 0xaaaa02e8);
    }
    qtest_writel(s, base + 0x8000, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x64), ==, 8);
    g_assert_cmpuint(qtest_readl(s, base + 0x38), ==, 8);
    /* Reset while a transfer is pending must abort its timer and FIFO. */
    qtest_writel(s, base + 0x1000c, 1);
    qtest_writel(s, base + 0x10010, 1);
    i2c_test_step(s, 50);
    g_assert_cmphex(qtest_readl(s, base + 0x80), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x38), ==, 0);
    qtest_quit(s);
}

static void dma_test_config(QTestState *s, uint64_t base, unsigned c,
                            uint32_t cfg, uint32_t adicr)
{
    uint64_t ch = base + 0x2000 + c * 0x20;
    /* Independent fixtures take over the native LMU APU from reset. */
    for (unsigned bank = 0; bank < 6; bank++) {
        uint64_t lmu_cfg = 0xfb000000ULL + bank * 0x10000;
        qtest_writel(s, lmu_cfg + 0x70, 0);
        qtest_writel(s, lmu_cfg + 0x300, qtest_readl(s, lmu_cfg + 0x300) | 0x00ff0000);
        qtest_writel(s, lmu_cfg + 0x304, qtest_readl(s, lmu_cfg + 0x304) | 0xff);
    }
    qtest_writel(s, base + 0x1030, 0x80000000);
    qtest_writel(s, base + 0x1800 + c * 4, 0x10);
    qtest_writel(s, ch + 8, 0xB0400100);
    qtest_writel(s, ch + 0xc, 0xB0480100);
    qtest_writel(s, ch + 0x10, adicr);
    qtest_writel(s, ch + 0x14, cfg);
}

static void test_dma_transfer(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint8_t input[64], output[64];
    for (unsigned i = 0; i < sizeof(input); i++) {
        input[i] = i * 7 + 3;
    }
    qtest_memwrite(s, 0xB0400100, input, sizeof(input));

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000ULL + unit * 0x4000;
        unsigned c = unit ? 63 : 127;
        uint64_t ch = base + 0x2000 + c * 0x20;
        uint64_t src = 0xF4432000ULL + ((unit ? 608 : 460) + c) * 4;
        qtest_memset(s, 0xB0480100, 0, sizeof(input));
        g_assert_cmphex(qtest_readb(s, base), ==, 3);
        qtest_writel(s, base + 0x24, 12);
        qtest_writel(s, base + 0x24, 9);
        g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 1);
        qtest_writel(s, base, 0);
        qtest_writel(s, src, 0x400 | 60);
        /* 4 x 128-bit transfers, CRC SWAP must not swap payload bytes. */
        dma_test_config(s, base, c, 4 | (4U << 21) | (1U << 19) |
                        (1U << 27), 0x08000088);
        qtest_writel(s, base + 0x1e00 + c * 4, 1U << 16);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0);
        qtest_writel(s, ch + 0x1c, 1U << 31);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 4);
        /* Active transfer configuration is not writable. */
        qtest_writel(s, ch + 0x14, 7U << 21);
        for (unsigned n = 0; n < 4; n++) {
            qtest_clock_step(s, 1000);
        }
        qtest_memread(s, 0x90480100, output, sizeof(output));
        g_assert_cmpmem(output, sizeof(output), input, sizeof(input));
        g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xB0400140);
        g_assert_cmphex(qtest_readl(s, ch + 0xc), ==, 0xB0480140);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 1U << 18);
        g_assert_cmphex(qtest_readl(s, base + 0x1e00 + c * 4) & 0xb, ==, 0);
        g_assert_true(qtest_readl(s, src) & (1U << 24));
        qtest_writel(s, ch + 0x1c, 1U << 26);
        qtest_writel(s, src, 0x400 | 60 | (1U << 25));
        g_assert_false(qtest_readl(s, src) & (1U << 24));
    }
    qtest_quit(s);
}

static void test_dma_requests(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4410000, ch = base + 0x2000;
    qtest_writel(s, base, 0);
    qtest_writel(s, 0xB0400100, 0x44332211);
    /* Two 8-bit moves per request, source wraps within four bytes. */
    dma_test_config(s, base, 0, 3 | (1U << 16) | (1U << 20),
                    0x09100288);
    qtest_writel(s, base + 0x1e00, 1U << 16);
    qtest_set_irq_in(s, "/machine/soc/dma0", "request", 0, 1);
    qtest_set_irq_in(s, "/machine/soc/dma0", "request", 0, 0);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 2);
    g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0x2211);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 2);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0x10001);
    g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xB0400100);
    qtest_writel(s, ch + 0x1c, (1U << 25) | (1U << 26));
    qtest_writel(s, base + 0x1e00, 1U << 8);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 1);
    qtest_writel(s, base + 0x1e00, 1U << 24);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readw(s, 0xB0480104), ==, 0x2211);
    g_assert_true(qtest_readl(s, base + 0x1e00) & 2);
    /* Channel reset is clocked and aborts a pending operation. */
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_writel(s, base + 0x1e00, 1);
    g_assert_true(qtest_readl(s, base + 0x1e00) & 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, ch + 0x14), ==,
                    3 | (1U << 16) | (1U << 20));
    g_assert_cmphex(qtest_readl(s, base + 0x1e00), ==, 0);
    /* Zero TREL is one transfer, not an underflow or a stalled channel. */
    dma_test_config(s, base, 0, 0, 0x08000088);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 1U << 18);
    qtest_quit(s);
}

static void test_dma_channel_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000;
        unsigned channel = unit ? 63 : 127;
        uint64_t ch = base + 0x2000 + channel * 0x20;
        uint64_t tsr = base + 0x1e00 + channel * 4;

        qtest_writel(s, base, 0);
        for (unsigned circular = 0; circular < 4; circular++) {
            uint32_t cfg = 3 | (2U << 21) | (1U << 19) | (1U << 28);
            uint32_t adicr = 0x08006588 | (circular << 20);
            uint32_t source, dest, crc, acrc;

            dma_test_config(s, base, channel, cfg, adicr);
            qtest_writel(s, ch, 0x12345678);
            qtest_writel(s, ch + 4, 0x87654321);
            qtest_writel(s, ch + 8, 0xB040012c);
            qtest_writel(s, ch + 0xc, 0xB048013c);
            qtest_writel(s, ch + 0x18, 0xB0400180);
            qtest_writel(s, 0xB040012c, 0xaabbccdd);
            qtest_writel(s, tsr, (1U << 16) | 0x30);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_writel(s, tsr, (1U << 8) | 0x30);
            qtest_clock_step_next(s);
            g_assert_cmphex(qtest_readl(s, 0xB048013c), ==, 0xaabbccdd);
            g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 2);
            source = qtest_readl(s, ch + 8);
            dest = qtest_readl(s, ch + 0xc);
            crc = qtest_readl(s, ch);
            acrc = qtest_readl(s, ch + 4);
            qtest_writel(s, tsr, 0x31);
            g_assert_true(qtest_readl(s, tsr) & 1);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, tsr), ==, 0x30);
            g_assert_cmphex(qtest_readl(s, ch), ==, crc);
            g_assert_cmphex(qtest_readl(s, ch + 4), ==, acrc);
            g_assert_cmphex(qtest_readl(s, ch + 8), ==,
                            circular & 1 ? source & ~31U : 0);
            g_assert_cmphex(qtest_readl(s, ch + 0xc), ==,
                            circular & 2 ? dest & ~63U : 0);
            g_assert_cmphex(qtest_readl(s, ch + 0x10), ==, adicr);
            g_assert_cmphex(qtest_readl(s, ch + 0x14), ==, cfg & ~(1U << 28));
            g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, 0);
            g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0);
            /* Reinitialize addresses; retained width/count configuration works. */
            qtest_writel(s, ch + 8, 0xB040012c);
            qtest_writel(s, ch + 0xc, 0xB0480100);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0xaabbccdd);
            g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_dma_errors(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4414000, ch = base + 0x2000;
    qtest_writel(s, base, 0);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    g_assert_cmphex(qtest_readl(s, base + 0x84), ==, 0);
    qtest_set_irq_in(s, "/machine/soc/dma1", "request", 0, 1);
    qtest_set_irq_in(s, "/machine/soc/dma1", "request", 0, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x84), ==, 0x10000);
    g_assert_false(qtest_readl(s, 0xF4432970) & (1U << 24));
    qtest_writel(s, base + 0x88, 0x10000);
    g_assert_cmphex(qtest_readl(s, base + 0x84), ==, 0);
    dma_test_config(s, base, 0, 1, 0x08000088);
    qtest_writel(s, base + 0x1044, 0x30000);
    qtest_writel(s, ch + 8, 0xD8000000);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0x10000);
    g_assert_true(qtest_readl(s, 0xF4432930) & (1U << 24));
    g_assert_true(qtest_readl(s, ch + 0x1c) & (1U << 18));
    qtest_writel(s, base + 0x104c, 0x10000);
    dma_test_config(s, base, 0, 1, 0x08000088);
    qtest_writel(s, ch + 0xc, 0xD8000000);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0x20000);
    qtest_writel(s, base + 0x104c, 0x20000);
    /* Reserved width and shadow encodings must not report DONE. */
    dma_test_config(s, base, 0, 1 | (7U << 21), 0x08000088);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0x80000);
    qtest_writel(s, base + 0x104c, 0x80000);
    dma_test_config(s, base, 0, 1, 0x08030088);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0x80000);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base), ==, 3);
    g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0);
    qtest_quit(s);
}

static void test_dma_bus_error_recovery(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    /* First move faults below LMU; the next three must still transfer data. */
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000, ch = base + 0x2000;
        uint64_t err_irq = 0xF4432000 + (unit ? 588 : 440) * 4;
        uint64_t done_irq = 0xF4432000 + (unit ? 608 : 460) * 4;

        qtest_writel(s, base, 0);
        for (unsigned route = 0; route < 3; route++) {
            bool dest = route == 2, cached = route == 1;

            for (unsigned transaction = 0; transaction < 2; transaction++) {
                uint32_t source = dest ? 0xB0480100 :
                                  cached ? 0x903FFFFC : 0xB03FFFFC;
                uint32_t target = dest ? 0xB03FFFFC : 0xB0480100;

                qtest_memset(s, 0xB0400000, 0xa5, 16);
                qtest_memset(s, 0xB0480100, 0xa5, 16);
                for (unsigned m = dest ? 0 : 1; m < 4; m++) {
                    qtest_writel(s, source + m * 4, 0x11223340 + m);
                }
                dma_test_config(s, base, 0, 2 | (1U << 16) | (2U << 21) |
                                (transaction << 19) | (1U << 20), 0x08000088);
                qtest_writel(s, ch, 0);
                qtest_writel(s, ch + 4, 0);
                qtest_writel(s, ch + 8, source);
                qtest_writel(s, ch + 0xc, target);
                qtest_writel(s, ch + 0x1c, 1U << 26);
                qtest_writel(s, base + 0x104c, UINT32_MAX);
                qtest_writel(s, err_irq, (1U << 25) | (1U << 28));
                qtest_writel(s, done_irq, (1U << 25) | (1U << 28));
                qtest_writel(s, base + 0x1e00, 1U << 16); /* ECH */
                qtest_writel(s, ch + 0x1c, 1U << 31);
                qtest_clock_step_next(s);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x43fff, ==, 1);
                g_assert_cmphex(qtest_readl(s, ch + 8), ==, source + 8);
                g_assert_cmphex(qtest_readl(s, ch + 0xc), ==, target + 8);
                g_assert_cmphex(qtest_readl(s, target + 4), ==, 0x11223341);
                g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 10, ==,
                                transaction ? 8 : 0);
                g_assert_true(qtest_readl(s, err_irq) & (1U << 24));
                g_assert_false(qtest_readl(s, done_irq) & (1U << 24));
                if (!transaction) {
                    qtest_writel(s, ch + 0x1c, 1U << 31);
                }
                qtest_clock_step_next(s);
                for (unsigned m = 1; m < 4; m++) {
                    g_assert_cmphex(qtest_readl(s, target + m * 4), ==,
                                    0x11223340 + m);
                }
                if (!dest) {
                    g_assert_cmphex(qtest_readl(s, target), ==, 0xa5a5a5a5);
                }
                g_assert_cmphex(qtest_readl(s, ch + 8), ==, source + 16);
                g_assert_cmphex(qtest_readl(s, ch + 0xc), ==, target + 16);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x43fff, ==,
                                1U << 18);
                g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 10, ==, 0);
                g_assert_cmphex(qtest_readl(s, base + 0x1048), ==,
                                1U << (16 + dest));
                g_assert_true(qtest_readl(s, done_irq) & (1U << 24));
                /* Independent IEEE CRCs: failed moves contribute no address. */
                g_assert_cmphex(qtest_readl(s, ch), ==,
                                dest ? 0x6dd1922f : 0xf889cfd1);
                g_assert_cmphex(qtest_readl(s, ch + 4), ==,
                                dest ? 0xbc6bedff :
                                cached ? 0xf9626cb9 : 0x1934aabf);
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_bus_error_widths(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000, ch = base + 0x2000;

        qtest_writel(s, base, 0);
        for (unsigned dw = 0; dw < 7; dw++) {
            for (unsigned dest = 0; dest < 2; dest++) {
                unsigned width = 1U << dw;
                uint32_t source = dest ? 0xB0400100 : 0xD8000000;
                uint32_t target = dest ? 0xD8000000 : 0xB0480100;

                /* Three moves per transfer, two transfers, every move fails. */
                dma_test_config(s, base, 0, 2 | (5U << 16) | (dw << 21) |
                                (1U << 19), 0x08000088);
                qtest_writel(s, ch, 0x12345678);
                qtest_writel(s, ch + 4, 0x87654321);
                qtest_writel(s, ch + 8, source);
                qtest_writel(s, ch + 0xc, target);
                qtest_writel(s, ch + 0x1c, 1U << 26);
                qtest_writel(s, base + 0x104c, UINT32_MAX);
                qtest_memset(s, 0xB0480100, 0xa5, 6 * width);
                qtest_writel(s, ch + 0x1c, 1U << 31);
                for (unsigned transfer = 0; transfer < 2; transfer++) {
                    qtest_clock_step_next(s);
                    g_assert_cmphex(qtest_readl(s, ch + 8), ==,
                                    source + 3 * width * (transfer + 1));
                    g_assert_cmphex(qtest_readl(s, ch + 0xc), ==,
                                    target + 3 * width * (transfer + 1));
                    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x43fff, ==,
                                    transfer ? 1U << 18 : 1);
                }
                g_assert_cmphex(qtest_readl(s, base + 0x1048), ==,
                                (1U << (16 + dest)) | (1U << 18));
                if (!dest) {
                    uint8_t output[384], expected[384];

                    memset(expected, 0xa5, sizeof(expected));
                    qtest_memread(s, target, output, 6 * width);
                    g_assert_cmpmem(output, 6 * width, expected, 6 * width);
                    g_assert_cmphex(qtest_readl(s, ch), ==, 0x12345678);
                    g_assert_cmphex(qtest_readl(s, ch + 4), ==, 0x87654321);
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_error_events(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000, ch = base + 0x2000;
        uint64_t irq = 0xF4432000 + (unit ? 588 : 440) * 4;
        uint64_t gerr = irq + 16 * 4;

        qtest_writel(s, base, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x1044), ==, 0x24030000);
        /* No-RP status and overflow persist independently of ETRL. */
        for (unsigned event = 0; event < 4; event++) {
            qtest_writel(s, base + 0x1800, 0x10);
            qtest_writel(s, base + 0x1e00, event ? 1U << 4 : 0);
            qtest_writel(s, base + 0x1800, 0);
            if (event < 3) {
                qtest_writel(s, gerr, (1U << 25) | (1U << 28));
            }
            /* Unassigned channels reject software TCS access. Generate the
             * documented no-RP error using an external hardware request. */
            qtest_set_irq_in(s, unit ? "/machine/soc/dma1" : "/machine/soc/dma0",
                             "request", 0, 1);
            qtest_set_irq_in(s, unit ? "/machine/soc/dma1" : "/machine/soc/dma0",
                             "request", 0, 0);
            g_assert_cmphex(qtest_readl(s, base + 0x84), ==,
                            event ? 0x50000 : 0x10000);
            g_assert_cmpint(!!(qtest_readl(s, gerr) & (1U << 24)), ==, !!event);
            g_assert_cmpint(!!(qtest_readl(s, gerr) & (1U << 27)), ==, event == 3);
        }
        qtest_writel(s, base + 0x88, 0x50000);
        /* Repeated TCS errors, even while the previous status remains set. */
        dma_test_config(s, base, 0, 1, 0x08030088);
        for (unsigned event = 0; event < 3; event++) {
            if (event < 2) {
                qtest_writel(s, irq, (1U << 25) | (1U << 28));
            }
            qtest_writel(s, ch + 0x1c, 1U << 31);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==,
                            event ? 0xc0000 : 0x80000);
            g_assert_true(qtest_readl(s, irq) & (1U << 24));
            g_assert_cmpint(!!(qtest_readl(s, irq) & (1U << 27)), ==, event == 2);
        }
        for (unsigned dest = 0; dest < 2; dest++) {
            uint32_t error = 1U << (16 + dest);

            qtest_writel(s, base + 0x104c, UINT32_MAX);
            qtest_writel(s, irq, (1U << 25) | (1U << 28));
            dma_test_config(s, base, 0, 1, 0x08000088);
            qtest_writel(s, ch + (dest ? 0xc : 8), 0xD8000000);
            qtest_writel(s, base + 0x1044, 0);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, error);
            g_assert_false(qtest_readl(s, irq) & (1U << 24));
            qtest_writel(s, base + 0x1044, error);
            /* Enabling a previously masked status must not replay the event. */
            g_assert_false(qtest_readl(s, irq) & (1U << 24));
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, error | 0x40000);
            g_assert_true(qtest_readl(s, irq) & (1U << 24));
            qtest_writel(s, irq, (1U << 25) | (1U << 28));
            qtest_writel(s, base + 0x104c, 0x40000);
            g_assert_false(qtest_readl(s, irq) & (1U << 24));
            qtest_writel(s, base + 0x1040, 1);
            g_assert_cmphex(qtest_readl(s, base + 0x1040), ==, 0);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, error);
            g_assert_true(qtest_readl(s, irq) & (1U << 24));
            qtest_writel(s, base + 0x1040, 1);
            g_assert_true(qtest_readl(s, irq) & (1U << 27));
        }
        qtest_writel(s, base + 0x104c, UINT32_MAX);
        qtest_writel(s, base + 0x1030, 0); /* Assigned RP is now invalid. */
        for (unsigned event = 0; event < 3; event++) {
            qtest_writel(s, irq, (1U << 25) | (1U << 28));
            qtest_writel(s, base + 0x1e00, event ? 1U << 4 : 0);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==,
                            0x80000000U | (event ? 0x40000 : 0));
            g_assert_cmpint(!!(qtest_readl(s, irq) & (1U << 24)), ==, !!event);
            g_assert_false(qtest_readl(s, irq) & (1U << 27));
        }
    }
    qtest_quit(s);
}

static void test_dma_crc(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint8_t input[64], output[64];
    static const uint32_t crc[] = {
        0x07235719, 0x79635e80, 0x85e34db2, 0x85e34db2,
        0x85e34db2, 0x85e34db2, 0x85e34db2,
    };

    for (unsigned i = 0; i < sizeof(input); i++) {
        input[i] = i;
    }
    qtest_memwrite(s, 0xB0400100, input, sizeof(input));
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000ULL + unit * 0x4000;
        uint64_t ch = base + 0x2000;
        qtest_writel(s, base, 0);
        for (unsigned swap = 0; swap < 2; swap++) {
            for (unsigned dw = 0; dw < 7; dw++) {
                unsigned count = sizeof(input) >> dw;
                dma_test_config(s, base, 0, count | (dw << 21) |
                                (swap << 27) | (1U << 19), 0x08000088);
                qtest_writel(s, ch, 0x10203040);
                qtest_writel(s, ch + 4, 0);
                qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
                for (unsigned i = 0; i < count; i++) {
                    qtest_clock_step(s, 1000);
                }
                qtest_memread(s, 0xB0480100, output, sizeof(output));
                g_assert_cmpmem(output, sizeof(output), input, sizeof(input));
                g_assert_cmphex(qtest_readl(s, ch), ==,
                                swap ? 0x07235719 : crc[dw]);
            }
        }
        /* Infineon KBA234277: two word moves, published address/data CRCs. */
        dma_test_config(s, base, 0, 2 | (2U << 21) | (1U << 19), 0x08000088);
        qtest_writel(s, ch, 0);
        qtest_writel(s, ch + 4, 0);
        qtest_writel(s, ch + 8, 0x70001F14);
        qtest_writel(s, ch + 0xc, 0x70001BF4);
        qtest_writel(s, 0x70001F14, 0xDEADBEEF);
        qtest_writel(s, 0x70001F18, 0xC0CAC01A);
        qtest_writel(s, ch + 0x1c, 1U << 31);
        qtest_clock_step(s, 1000);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, ch), ==, 0x0660F846);
        g_assert_cmphex(qtest_readl(s, ch + 4), ==, 0x38743952);
    }
    qtest_quit(s);
}

static void dma_test_tcs(QTestState *s, uint64_t address, uint32_t mode,
                         uint32_t next, uint32_t status, uint32_t address_crc)
{
    /* Poison CRC fields: DMALL clears them, ACCLL/CHKLL retain prior CRCs. */
    const uint32_t words[] = { 0xDEADBEEF, address_crc,
        0xB0400200, 0xB0480200, 0x08000088 | (mode << 16),
        2 | (2U << 21) | (1U << 19), next, status };
    for (unsigned i = 0; i < ARRAY_SIZE(words); i++) {
        qtest_writel(s, address + i * 4, words[i]);
    }
}

static void test_dma_linked_list(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4410000, ch = base + 0x2000;
    const uint64_t src = 0xF4432000 + 460 * 4;

    qtest_writel(s, base, 0);
    qtest_writel(s, src, 0x400 | 60);
    qtest_writel(s, 0xB0400100, 0xDEADBEEF);
    qtest_writel(s, 0xB0400104, 0xC0CAC01A);
    qtest_writel(s, 0xB0400200, 0x12345678);
    qtest_writel(s, 0xB0400204, 0x87654321);
    for (unsigned mode = 12; mode <= 14; mode++) {
        qtest_memset(s, 0xB0480100, 0, 0x108);
        dma_test_config(s, base, 0, 2 | (2U << 21) | (1U << 19),
                        0x00000088 | (mode << 16));
        qtest_writel(s, ch, 0);
        qtest_writel(s, ch + 4, 0);
        qtest_writel(s, ch + 0x18, 0xB0401000);
        dma_test_tcs(s, 0xB0401000, mode, 0xB0401020, 1U << 31, 0x30A10238);
        /* A non-list terminal TCS never starts, even with SCH set. */
        dma_test_tcs(s, 0xB0401020, 0, 0, (1U << 31) | (1U << 18), 0xF4A24DD3);
        qtest_writel(s, 0xB0401020 + 0xc, 0xB0480300);
        qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
        for (unsigned i = 0; i < 6; i++) {
            qtest_clock_step(s, 1000);
        }
        g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0xDEADBEEF);
        g_assert_cmphex(qtest_readl(s, 0xB0480104), ==, 0xC0CAC01A);
        g_assert_cmphex(qtest_readl(s, 0xB0480200), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, 0xB0480204), ==, 0x87654321);
        g_assert_cmphex(qtest_readl(s, 0xB0480300), ==, 0);
        g_assert_cmphex(qtest_readl(s, ch), ==, mode == 12 ? 0 : 0x829DE665);
        g_assert_cmphex(qtest_readl(s, ch + 4), ==, mode == 12 ? 0 : 0xF4A24DD3);
        g_assert_cmphex(qtest_readl(s, ch + 0xc), ==, 0xB0480300);
        g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 8, ==, 0);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 1U << 18);
        g_assert_true(qtest_readl(s, src) & (1U << 24));
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0);
        qtest_writel(s, ch + 0x1c, 1U << 26);
        qtest_writel(s, src, 0x400 | 60 | (1U << 25));
    }
    qtest_quit(s);
}

static void test_dma_bus_error_link(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000, ch = base + 0x2000;

        qtest_writel(s, base, 0);
        for (unsigned dest = 0; dest < 2; dest++) {
            /* SER/DER finish a transaction and do not abort its next TCS. */
            dma_test_config(s, base, 0, 1 | (2U << 21), 0x080d0088);
            qtest_writel(s, ch + (dest ? 0xc : 8), 0xD8000000);
            qtest_writel(s, ch + 0x18, 0xB0401000);
            dma_test_tcs(s, 0xB0401000, 13, 0xB0401020, 1U << 31, 0);
            dma_test_tcs(s, 0xB0401020, 0, 0, 0, 0);
            qtest_writel(s, 0xB0400200, 0x12345678);
            qtest_writel(s, 0xB0400204, 0x87654321);
            qtest_memset(s, 0xB0480200, 0xa5, 8);
            qtest_writel(s, base + 0x104c, UINT32_MAX);
            qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
            qtest_clock_step_next(s);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==,
                            1U << (16 + dest));
            g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xB0400200);
            g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 8, ==, 8);
            qtest_clock_step_next(s);
            g_assert_cmphex(qtest_readl(s, 0xB0480200), ==, 0x12345678);
            qtest_clock_step_next(s);
            g_assert_cmphex(qtest_readl(s, 0xB0480204), ==, 0x87654321);
            g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 8, ==, 0);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==,
                            1U << (16 + dest));
        }
    }
    qtest_quit(s);
}

static void test_dma_link_errors(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4414000, ch = base + 0x2000;
    const uint64_t src = 0xF4432000 + 588 * 4;

    qtest_writel(s, base, 0);
    qtest_writel(s, src, 0x400 | 61);
    qtest_writel(s, base + 0x1044, 1U << 26);
    qtest_writel(s, 0xB0400100, 0xDEADBEEF);
    for (unsigned kind = 0; kind < 3; kind++) {
        uint32_t mode = kind == 2 ? 14 : 12;
        uint32_t error = 1U << (kind == 2 ? 25 : 26);
        dma_test_config(s, base, 0, 1 | (2U << 21), mode << 16 | 0x88);
        qtest_writel(s, ch + 0x18, kind == 0 ? 0xD8000000 :
                     kind == 1 ? 0xB0401004 : 0xB0401000);
        dma_test_tcs(s, 0xB0401000, 14, 0, 1U << 31, 0xBAD00BAD);
        qtest_writel(s, base + 0x1e00, 1U << 16);
        qtest_writel(s, ch + 0x1c, 1U << 31);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, error);
        g_assert_true(qtest_readl(s, src) & (1U << 24));
        g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 10, ==, 0);
        g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xB0400104);
        g_assert_cmphex(qtest_readl(s, 0xB0480200), ==, 0);
        qtest_writel(s, base + 0x104c, error);
        qtest_writel(s, src, 0x400 | 61 | (1U << 25));
        g_assert_false(qtest_readl(s, src) & (1U << 24));
    }
    qtest_quit(s);
}

static void test_dma_link_control(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4410000, ch = base + 0x2000;

    qtest_writel(s, base, 0);
    qtest_writel(s, 0xB0400100, 0x11223344);
    qtest_writel(s, 0xB0400200, 0xAABBCCDD);
    for (unsigned old = 0; old < 2; old++) {
        for (unsigned bits = 0; bits < 4; bits++) {
            uint32_t ich = (bits & 1) ? 1U << 18 : 0;
            uint32_t cich = (bits & 2) ? 1U << 26 : 0;
            uint32_t expected = ich && cich ? old << 18 : ich;

            qtest_writel(s, ch + 0x1c, 1U << 26);
            qtest_writel(s, 0xF4432730, (1U << 25) | (1U << 28));
            if (old) {
                /* Seed ICH with a real completion; SIT only emits a request. */
                dma_test_config(s, base, 0, 1 | (2U << 21), 0x08000088);
                qtest_writel(s, ch + 0x1c, 1U << 31);
                qtest_clock_step(s, 1000);
            }
            /* IRDV=1 avoids setting ICH on the final TCOUNT=0 decrement. */
            dma_test_config(s, base, 0, 1 | (2U << 21), 0x100c0088);
            qtest_writel(s, ch + 0x18, 0xB0401000);
            /* SCH clear leaves a valid list entry loaded and waiting. */
            dma_test_tcs(s, 0xB0401000, 12, 0xB0401000, ich | cich, 0);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 8, ==, 0);
            g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, expected);
            g_assert_cmphex(qtest_readl(s, 0xF4432730) & (1U << 27), ==,
                            old && ich && !cich ? 1U << 27 : 0);
            g_assert_cmphex(qtest_readl(s, 0xB0480200), ==, 0);
        }
    }
    /* Cyclic lists advance on timer ticks and remain haltable/resettable. */
    dma_test_tcs(s, 0xB0401000, 13, 0xB0401000, 1U << 31, 0);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    for (unsigned i = 0; i < 8; i++) {
        qtest_clock_step(s, 1000);
    }
    g_assert_cmphex(qtest_readl(s, 0xB0480200), ==, 0xAABBCCDD);
    g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 8, ==, 8);
    qtest_writel(s, base + 0x1e00, 1U << 8);
    qtest_clock_step_next(s);
    g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 0x300, ==, 0x300);
    qtest_writel(s, 0xB0480200, 0);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0xB0480200), ==, 0);
    qtest_writel(s, base + 0x1e00, 1U << 24);
    for (unsigned i = 0; i < 4; i++) {
        qtest_clock_step(s, 1000);
    }
    g_assert_cmphex(qtest_readl(s, 0xB0480200), ==, 0xAABBCCDD);
    qtest_writel(s, base + 0x1e00, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x1e00), ==, 0);
    g_assert_cmphex(qtest_readl(s, ch + 0x14), ==, 0x00480002);
    qtest_quit(s);
}

static void test_dma_bus_moves(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4410000, ch = base + 0x2000;
    uint8_t input[64];
    const uint32_t expected[] = {
        0x1B1A1918, 0x1F1E1D1C, 0x03020100, 0x07060504,
        0x0B0A0908, 0x0F0E0D0C, 0x13121110, 0x17161514,
    };
    const uint32_t overlap[] = { 0x11223344, 0x55667788, 0x99AABBCC, 0xDDEEFF00 };

    qtest_writel(s, base, 0);
    for (unsigned i = 0; i < sizeof(input); i++) {
        input[i] = i;
    }
    qtest_memwrite(s, 0xB0400100, input, sizeof(input));
    qtest_writel(s, 0xB04800FC, 0xDEADBEEF);
    qtest_writel(s, 0xB0480120, 0xDEADBEEF);
    dma_test_config(s, base, 0, 1 | (5U << 21), 0x08000088);
    qtest_writel(s, ch + 8, 0xB0400108);
    qtest_writel(s, ch + 0xc, 0xB0480110);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step(s, 1000);
    for (unsigned i = 0; i < ARRAY_SIZE(expected); i++) {
        g_assert_cmphex(qtest_readl(s, 0xB0480100 + i * 4), ==, expected[i]);
    }
    g_assert_cmphex(qtest_readl(s, 0xB04800FC), ==, 0xDEADBEEF);
    g_assert_cmphex(qtest_readl(s, 0xB0480120), ==, 0xDEADBEEF);
    for (unsigned cached = 0; cached < 2; cached++) {
        for (unsigned i = 0; i < ARRAY_SIZE(overlap); i++) {
            qtest_writel(s, 0xB0400100 + i * 4, overlap[i]);
        }
        /* Four moves in one transfer; destination overlaps later source data. */
        dma_test_config(s, base, 0, 1 | (2U << 21) | (2U << 16), 0x08000088);
        qtest_writel(s, ch + 4, 0);
        qtest_writel(s, ch + 8, cached ? 0x90400100 : 0xB0400100);
        qtest_writel(s, ch + 0xc, 0xB0400104);
        qtest_writel(s, ch + 0x1c, 1U << 31);
        qtest_clock_step(s, 1000);
        for (unsigned i = 0; i < ARRAY_SIZE(overlap); i++) {
            g_assert_cmphex(qtest_readl(s, 0xB0400104 + i * 4), ==,
                            overlap[cached ? i : 0]);
        }
        if (cached) {
            g_assert_cmphex(qtest_readl(s, ch + 4), ==, 0xEEA114AF);
        }
    }
    /* SRI bursts require 64-bit alignment, even with a wider data width. */
    dma_test_config(s, base, 0, 1 | (4U << 21), 0x08000088);
    qtest_writel(s, ch + 8, 0xB0400104);
    qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 1U << 16);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x43fff, ==, 1U << 18);
    qtest_quit(s);
}

static void test_dma_arbitration(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000;
        unsigned highest = unit ? 63 : 127;
        const unsigned channels[] = { 0, highest - 1, highest };

        qtest_writel(s, base, 0);
        qtest_writel(s, 0xB0400100, 0x11223344);
        qtest_writel(s, 0xB0400104, 0x55667788);
        qtest_writel(s, 0xB0400108, 0x99aabbcc);
        qtest_memset(s, 0xB0480100, 0, 0x210);
        /* An idle ME takes the first arriving request. Start the two high
         * channels first; the third waits until one finishes its transaction. */
        for (unsigned i = 3; i--;) {
            uint64_t ch = base + 0x2000 + channels[i] * 0x20;

            dma_test_config(s, base, channels[i],
                            (i + 1) | (2U << 21) | (1U << 19), 0x08000088);
            qtest_writel(s, ch + 0xc, 0xB0480100 + i * 0x100);
            qtest_writel(s, ch + 0x1c, 1U << 31);
        }
        for (unsigned tick = 0; tick < 3; tick++) {
            qtest_clock_step_next(s);
            for (unsigned i = 0; i < 3; i++) {
                uint64_t ch = base + 0x2000 + channels[i] * 0x20;
                unsigned remaining = i ? MAX((int)i - (int)tick, 0) : tick < 2;

                g_assert_cmpuint(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, remaining);
                g_assert_cmphex(qtest_readl(s, 0xB0480100 + i * 0x100), ==,
                                i || tick == 2 ? 0x11223344 : 0);
            }
        }
        /* New higher-priority requests preempt at the next transfer boundary. */
        for (unsigned i = 0; i < 3; i++) {
            qtest_writel(s, base + 0x1e00 + channels[i] * 4, 1);
        }
        qtest_clock_step_next(s);
        for (unsigned i = 0; i < 3; i++) {
            uint64_t ch = base + 0x2000 + channels[i] * 0x20;

            dma_test_config(s, base, channels[i], 4 | (2U << 21) | (1U << 19),
                            0x08000088);
            qtest_writel(s, ch + 0xc, 0xB0480100 + i * 0x100);
            if (i < 2) {
                qtest_writel(s, ch + 0x1c, 1U << 31);
            }
        }
        qtest_clock_step(s, 20);
        qtest_writel(s, base + 0x2000 + highest * 0x20 + 0x1c, 1U << 31);
        qtest_clock_step_next(s);
        /* Both originally assigned transfers finish before high can run. */
        g_assert_cmpuint(qtest_readl(s, base + 0x201c) & 0x3fff, ==, 3);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c + highest * 0x20) & 0x3fff,
                         ==, 4);
        qtest_clock_step_next(s);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c) & 0x3fff, ==, 3);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c + (highest - 1) * 0x20) &
                         0x3fff, ==, 2);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c + highest * 0x20) & 0x3fff,
                         ==, 3);
        /* HALT waits for the assigned transfer, then releases its ME. */
        qtest_writel(s, base + 0x1e00 + highest * 4, 1U << 8);
        qtest_clock_step_next(s);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c) & 0x3fff, ==, 3);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c + highest * 0x20) & 0x3fff,
                         ==, 2);
        g_assert_cmphex(qtest_readl(s, base + 0x1e00 + highest * 4) & 0x300,
                        ==, 0x300);
        qtest_clock_step_next(s);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c) & 0x3fff, ==, 2);
        qtest_writel(s, base + 0x1e00 + highest * 4, 1U << 24);
        qtest_clock_step_next(s);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c) & 0x3fff, ==, 1);
        g_assert_cmpuint(qtest_readl(s, base + 0x201c + highest * 0x20) & 0x3fff,
                         ==, 1);
        /* Drain this unit before testing the other's independent timer. */
        qtest_clock_step(s, 1000);
    }
    qtest_quit(s);
}

static void test_dma_disable_drain(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    uint64_t value;

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        unsigned high = unit ? 63 : 127;
        uint64_t irq = 0xf4432000 + ((unit ? 608 : 460) + 1) * 4;

        qtest_writel(s, b, 0);
        for (unsigned i = 0; i < 12; i++) {
            qtest_writel(s, 0xb0400100 + i * 4, 0xaabb0000 + i);
        }
        qtest_memset(s, 0xb0480100, 0, 0x204);
        /* One transfer contains four moves; a transaction contains three
         * transfers. Only the transfer already on the ME may drain. */
        dma_test_config(s, b, 0, 3 | (2u << 21) | (2u << 16) | (1u << 19),
                        0x08000088);
        dma_test_config(s, b, 1, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x202c, 0xb0480200);
        dma_test_config(s, b, high, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x200c + high * 32, 0xb0480300);
        qtest_writel(s, irq, 0x400 | 60);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_clock_step(s, 20);
        qtest_writel(s, b + 0x203c, 1u << 31);
        qtest_writel(s, b + 0x201c + high * 32, 1u << 31);
        qtest_writel(s, b, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 1);
        /* Access restrictions start at DISR, before DISS is acknowledged. */
        const unsigned blocked[] = { 0x80, 0x1030, 0x1800, 0x1e00, 0x2008 };
        for (unsigned i = 0; i < ARRAY_SIZE(blocked); i++) {
            g_assert_cmphex(qtest_read_attrs(s, b + blocked[i], 4, cpu, &value),
                            ==, MEMTX_ERROR);
            g_assert_cmphex(qtest_write_attrs(s, b + blocked[i], 4, cpu, 0),
                            ==, MEMTX_ERROR);
        }
        g_assert_cmphex(qtest_read_attrs(s, b + 8, 4, cpu, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x0087c005);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x1020, 4, cpu, &value),
                        ==, MEMTX_OK);
        qtest_clock_step(s, 59);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        qtest_clock_step(s, 1);
        for (unsigned i = 0; i < 4; i++) {
            g_assert_cmphex(qtest_readl(s, 0xb0480100 + i * 4), ==, 0xaabb0000 + i);
        }
        g_assert_cmphex(qtest_readl(s, 0xb0480110), ==, 0);
        g_assert_cmphex(qtest_readl(s, b), ==, 1);
        qtest_clock_step(s, 19);
        g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0xaabb0000);
        g_assert_true(qtest_readl(s, irq) & (1u << 24));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480110), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0xb0480300), ==, 0);
        qtest_writel(s, b, 0);
        g_assert_cmpuint(qtest_readl(s, b + 0x201c) & 0x3fff, ==, 2);
        g_assert_cmphex(qtest_readl(s, b + 0x1e00 + high * 4) & 8, ==, 8);
        qtest_writel(s, irq, (1u << 25) | 0x400 | 60);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480300), ==, 0xaabb0000);
        qtest_clock_step(s, 80);
        for (unsigned i = 0; i < 12; i++) {
            g_assert_cmphex(qtest_readl(s, 0xb0480100 + i * 4), ==, 0xaabb0000 + i);
        }
        g_assert_cmpuint(qtest_readl(s, b + 0x201c) & 0x3fff, ==, 0);
        g_assert_false(qtest_readl(s, irq) & (1u << 24));
    }
    qtest_quit(s);
}

static void test_dma_disable_cancel(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, b, 0);
        dma_test_config(s, b, 0, 3 | (2u << 21) | (1u << 19), 0x08000088);
        qtest_writel(s, 0xb0400100, 0x12345678);
        qtest_writel(s, 0xb0400104, 0x87654321);
        qtest_memset(s, 0xb0480100, 0, 12);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_clock_step(s, 20);
        qtest_writel(s, b, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 1);
        qtest_clock_step(s, 20);
        qtest_writel(s, b, 0);
        g_assert_cmphex(qtest_readl(s, b), ==, 0);
        qtest_clock_step(s, 39);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        /* Cancelling DISR preserves the first deadline and permits the
         * next transfer. A second DISR drains exactly that transfer. */
        qtest_writel(s, b, 1);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0x87654321);
        g_assert_cmphex(qtest_readl(s, 0xb0480108), ==, 0);
    }
    qtest_quit(s);
}

static void test_dma_disable_ir(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        uint64_t src = 0xf4432000 + (280 + unit) * 4;
        uint32_t config = (1u << 23) | ((7 + unit) << 12) | 1;

        qtest_writel(s, b, 0);
        dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
        dma_test_config(s, b, 1, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x202c, 0xb0480200);
        qtest_writel(s, b + 0x1e04, 1u << 16);
        qtest_writel(s, 0xb0400100, 0x12345678);
        qtest_memset(s, 0xb0480100, 0, 0x104);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_writel(s, b, 1);
        qtest_writel(s, src, config | (1u << 26));
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0);
        g_assert_true(qtest_readl(s, src) & (1u << 24));
        qtest_clock_step(s, 1000);
        g_assert_true(qtest_readl(s, src) & (1u << 24));
        qtest_writel(s, b, 0);
        qtest_clock_step(s, 80);
        g_assert_false(qtest_readl(s, src) & (1u << 24));
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0x12345678);
    }
    qtest_quit(s);
}

static void test_dma_inflight_halt_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        qtest_writel(s, b, 0);
        for (unsigned reset = 0; reset < 2; reset++) {
            dma_test_config(s, b, 0, 3 | (2u << 21) | (2u << 16) | (1u << 19),
                            0x08000088);
            qtest_memset(s, 0xb0400100, 0xa5, 48);
            qtest_memset(s, 0xb0480100, 0, 48);
            qtest_writel(s, b + 0x201c, 1u << 31);
            qtest_clock_step(s, 20);
            qtest_writel(s, b + 0x1e00, reset ? 1 : 1u << 8);
            g_assert_cmphex(qtest_readl(s, b + 0x1e00) & 0x301, ==,
                            reset ? 1 : 0x100);
            qtest_clock_step(s, 59);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
            qtest_clock_step(s, 1);
            for (unsigned i = 0; i < 4; i++) {
                g_assert_cmphex(qtest_readl(s, 0xb0480100 + i * 4), ==, 0xa5a5a5a5);
            }
            g_assert_cmphex(qtest_readl(s, b + 0x1e00) & 0x301, ==,
                            reset ? 0 : 0x300);
            g_assert_cmpuint(qtest_readl(s, b + 0x201c) & 0x3fff, ==, reset ? 0 : 2);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0xb0480110), ==, 0);
            if (!reset) {
                qtest_writel(s, b + 0x1e00, 1u << 24);
                qtest_clock_step(s, 80);
                qtest_clock_step(s, 80);
                g_assert_cmphex(qtest_readl(s, 0xb048012c), ==, 0xa5a5a5a5);
            } else {
                g_assert_cmphex(qtest_readl(s, b + 0x2008), ==, 0);
                g_assert_cmphex(qtest_readl(s, b + 0x200c), ==, 0);
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_disable_errors_links(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned kind = 0; kind < 4; kind++) {
            QTestState *s = qtest_init("-machine tc4z -nic none "
                                       "-global tc4z-soc.watchdog-boot-firmware=off");
            uint64_t b = 0xf4410000 + unit * 0x4000;
            uint64_t err = 0xf4432000 + (unit ? 588 : 440) * 4;
            unsigned c = kind == 3 ? 1 : 0;
            uint64_t ch = b + 0x2000 + c * 32;

            qtest_writel(s, b, 0);
            qtest_writel(s, 0xb0400100, 0x12345678);
            qtest_writel(s, 0xb0400200, 0x87654321);
            qtest_writel(s, 0xb0400204, 0xaabbccdd);
            qtest_writel(s, err, 0x400 | 61);
            dma_test_config(s, b, c, 1 | (2u << 21) | (kind == 3 ? 1u << 28 : 0),
                            0x08000088 | (kind == 2 ? 12u << 16 : 0));
            if (kind < 2) {
                qtest_writel(s, ch + (kind ? 0xc : 8), 0xd8000000);
            } else if (kind == 2) {
                qtest_writel(s, ch + 0x18, 0xb0401000);
                dma_test_tcs(s, 0xb0401000, 12, 0xb0401020, 1u << 31, 0);
                dma_test_tcs(s, 0xb0401020, 0, 0, 0, 0);
            } else {
                dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
                qtest_writel(s, b + 0x200c, 0xb0480200);
            }
            qtest_writel(s, ch + 0x1c, 1u << 31);
            qtest_writel(s, b, 1);
            qtest_clock_step(s, 80);
            g_assert_cmphex(qtest_readl(s, b), ==, 3);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, kind < 2 ? 0 : 0x12345678);
            g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0);
            g_assert_cmphex(qtest_readl(s, err) & (1u << 24), ==,
                            kind < 2 ? 1u << 24 : 0);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0);
            qtest_writel(s, b, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x1048), ==,
                            kind < 2 ? 1u << (16 + kind) : 0);
            if (kind >= 2) {
                g_assert_true(qtest_readl(s, b + 0x1e00) & 8);
                qtest_clock_step(s, 80);
                g_assert_cmphex(qtest_readl(s, 0xb0480200), ==,
                                kind == 2 ? 0x87654321 : 0x12345678);
                if (kind == 2) {
                    qtest_clock_step(s, 80);
                    g_assert_cmphex(qtest_readl(s, 0xb0480204), ==, 0xaabbccdd);
                }
            }
            qtest_quit(s);
        }
    }
}

static void test_dma_disable_clock(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    uint32_t clock = qtest_readl(s, 0xf0064400);

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        qtest_writel(s, b, 0);
        dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x200c, 0xb0480100 + unit * 4);
        qtest_writel(s, b + 0x201c, 1u << 31);
    }
    qtest_writel(s, 0xb0400100, 0x12345678);
    qtest_clock_step(s, 20);
    /* Select the powered-down system PLL, suspending fSRI. In-flight ME
     * ownership survives the external gate; DISR must still wait for it. */
    qtest_writel(s, 0xf0064400, clock & ~3u);
    for (unsigned unit = 0; unit < 2; unit++) {
        qtest_writel(s, 0xf4410000 + unit * 0x4000, 1);
    }
    qtest_clock_step(s, 1000);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmphex(qtest_readl(s, 0xf4410000 + unit * 0x4000), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0xb0480100 + unit * 4), ==, 0);
    }
    qtest_writel(s, 0xf0064400, clock);
    qtest_clock_step(s, 59);
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
    qtest_clock_step(s, 1);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmphex(qtest_readl(s, 0xf4410000 + unit * 0x4000), ==, 3);
        g_assert_cmphex(qtest_readl(s, 0xb0480100 + unit * 4), ==, 0x12345678);
    }
    qtest_quit(s);
}

static void test_dma_disable_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_DMA_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_DMA_OLD is required for DMA migration");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-dma-drain-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_DMA_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        qtest_writel(from, b, 0);
        for (unsigned c = 0; c < 3; c++) {
            dma_test_config(from, b, c, 1 | (2u << 21), 0x08000088);
            qtest_writel(from, b + 0x200c + c * 32, 0xb0480100 + unit * 0x100 + c * 4);
        }
        qtest_writel(from, b + 0x201c, 1u << 31);
    }
    qtest_writel(from, 0xb0400100, 0x12345678);
    qtest_clock_step(from, 20);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        qtest_writel(from, b + 0x203c, 1u << 31);
        qtest_writel(from, b + 0x205c, 1u << 31);
        if (!legacy) {
            qtest_writel(from, b, 1);
        }
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 58);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmphex(qtest_readl(to, 0xb0480100 + unit * 0x100), ==, 0);
        g_assert_cmphex(qtest_readl(to, 0xb0480104 + unit * 0x100), ==, 0);
        g_assert_cmphex(qtest_readl(to, 0xb0480108 + unit * 0x100), ==, 0);
    }
    qtest_clock_step(to, 1);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t out = 0xb0480100 + unit * 0x100;
        g_assert_cmphex(qtest_readl(to, out), ==, legacy ? 0 : 0x12345678);
        g_assert_cmphex(qtest_readl(to, out + 4), ==, legacy ? 0x12345678 : 0);
        g_assert_cmphex(qtest_readl(to, out + 8), ==, legacy ? 0x12345678 : 0);
        g_assert_cmphex(qtest_readl(to, 0xf4410000 + unit * 0x4000), ==, legacy ? 0 : 1);
    }
    qtest_clock_step(to, 20);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        uint64_t out = 0xb0480100 + unit * 0x100;
        g_assert_cmphex(qtest_readl(to, out + 4), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(to, b), ==, legacy ? 0 : 3);
        if (!legacy) {
            qtest_writel(to, b, 0);
        }
    }
    qtest_clock_step(to, 80);
    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned c = 0; c < 3; c++) {
            g_assert_cmphex(qtest_readl(to, 0xb0480100 + unit * 0x100 + c * 4),
                            ==, 0x12345678);
        }
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_dma_conditional_list(void)
{
    static const struct {
        uint32_t pattern, crc;
        uint8_t second, count, selected;
    } cases[] = {
        { 0x000f4430, 0xd40ce85d, 0x3a, 2, 0 },
        { 0x0f004430, 0xf30ea9f7, 0x4b, 2, 1 },
        { 0x0f0f3030, 0xd40ce85d, 0x3a, 2, 0 },
        { 0x00004430, 0xfac73763, 0x22, 3, 0 },
    };
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000, ch = base + 0x2000;
        uint64_t irq = 0xF4432000 + (unit ? 608 : 460) * 4;

        qtest_writel(s, base, 0);
        for (unsigned select = 0; select < 2; select++) {
            for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
                uint8_t input[] = { 0x11, cases[i].second, 0x33 };

                qtest_writel(s, base + 0x1e00, 1);
                qtest_clock_step(s, 1000);
                qtest_memwrite(s, 0xB0400100, input, sizeof(input));
                qtest_memset(s, 0xB0480100, 0, 4);
                dma_test_config(s, base, 0, 3 | (select << 26) | (1U << 19),
                                0x500f0088);
                qtest_writel(s, ch, 0); /* Channel reset preserves CRC. */
                qtest_writel(s, base + 0x1038 + select * 4, cases[i].pattern);
                qtest_writel(s, base + 0x1038 + (1 - select) * 4, 0);
                qtest_writel(s, ch + 4, 0xB0401020);
                qtest_writel(s, ch + 0x18, 0xB0401000);
                for (unsigned node = 0; node < 2; node++) {
                    dma_test_tcs(s, 0xB0401000 + node * 32, 0, 0,
                                 (1U << 31) | (1U << 18), 0xa0b0c000 + node);
                    qtest_writel(s, 0xB040100c + node * 32,
                                 0xB0480300 + node * 0x100);
                }
                qtest_writel(s, irq, (1U << 25) | (1U << 28));
                qtest_writel(s, ch + 0x1c, 1U << 31);
                for (unsigned move = 0; move < cases[i].count; move++) {
                    qtest_clock_step(s, 1000);
                }
                for (unsigned move = 0; move < 3; move++) {
                    g_assert_cmphex(qtest_readb(s, 0xB0480100 + move), ==,
                                    move < cases[i].count ? input[move] : 0);
                }
                g_assert_cmphex(qtest_readl(s, ch), ==, cases[i].crc);
                g_assert_cmphex(qtest_readl(s, ch + 4), ==,
                                0xa0b0c000 + cases[i].selected);
                g_assert_cmphex(qtest_readl(s, ch + 0xc), ==,
                                0xB0480300 + cases[i].selected * 0x100);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 1U << 18);
                g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 8, ==, 0);
                g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0);
                g_assert_true(qtest_readl(s, irq) & (1U << 24));
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_conditional_chain(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4410000, ch = base + 0x2000;

    qtest_writel(s, base, 0);
    qtest_writel(s, 0xB0400100, 0x11);
    qtest_writel(s, 0xB0400200, 0x33);
    qtest_writel(s, base + 0x1038, 0x0000aa11);
    qtest_writel(s, base + 0x103c, 0x00003322);
    dma_test_config(s, base, 0, 3 | (1U << 19), 0x080f0088);
    qtest_writel(s, ch + 4, 0xD8000000);
    qtest_writel(s, ch + 0x18, 0xB0401000);
    dma_test_tcs(s, 0xB0401000, 15, 0xD8000000, 1U << 31, 0xB0401020);
    qtest_writel(s, 0xB0401014, 3 | (4U << 24) | (1U << 19));
    dma_test_tcs(s, 0xB0401020, 0, 0, 1U << 18, 0x11223344);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step_next(s);
    g_assert_cmphex(qtest_readl(s, ch + 4), ==, 0xB0401020);
    qtest_clock_step_next(s);
    g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0x11);
    g_assert_cmphex(qtest_readl(s, 0xB0480200), ==, 0x33);
    g_assert_cmphex(qtest_readl(s, ch + 4), ==, 0x11223344);
    g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0);
    /* Selected invalid/unaligned TCS aborts after the matching data write. */
    for (unsigned bad = 0; bad < 2; bad++) {
        qtest_writel(s, base + 0x1e00, 1);
        qtest_clock_step(s, 1000);
        dma_test_config(s, base, 0, 3, 0x500f0088);
        qtest_writel(s, ch + 0x18, bad ? 0xB0401004 : 0xD8000000);
        qtest_writel(s, ch + 0x1c, 1U << 31);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 1U << 26);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 2);
        g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xB0400101);
        qtest_writel(s, base + 0x104c, 1U << 26);
    }
    for (unsigned invalid = 0; invalid < 5; invalid++) {
        uint32_t cfg = 1 | (invalid == 0 ? 1U << 21 :
                            invalid == 1 ? 1U << 16 :
                            invalid == 2 ? 1U << 24 : 0);
        qtest_writel(s, base + 0x1e00, 1);
        qtest_clock_step(s, 1000);
        dma_test_config(s, base, 0, cfg,
                        0x000f0088 | (invalid == 3 ? 1U << 22 : 0));
        if (invalid == 4) {
            qtest_writel(s, ch + 8, 0x90400100);
        }
        qtest_writel(s, ch + 0x1c, 1U << 31);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 1U << 19);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0);
        qtest_writel(s, base + 0x104c, 1U << 19);
    }
    qtest_quit(s);
}

static void test_dma_double_buffer(void)
{
    static const uint32_t payload[] = {
        0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00, 0x01020304,
    };
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000, ch = base + 0x2000;
        uint64_t errirq = 0xF4432000 + (unit ? 588 : 440) * 4;

        qtest_writel(s, base, 0);
        for (unsigned dest = 0; dest < 2; dest++) {
            for (unsigned etrl = 0; etrl < 2; etrl++) {
                unsigned pointer = dest ? 0xc : 8;
                uint32_t shadow = dest ? 0xB0480200 : 0xB0400200;
                uint32_t config = 2 | (2U << 21) | (1U << 20);

                qtest_writel(s, base + 0x1e00, 1);
                qtest_clock_step(s, 1000);
                qtest_writel(s, base + 0x104c, 0xff0f0000);
                qtest_writel(s, errirq, (1U << 25) | (1U << 28));
                qtest_memset(s, 0xB0480100, 0, 0x210);
                for (unsigned i = 0; i < ARRAY_SIZE(payload); i++) {
                    qtest_writel(s, 0xB0400100 + i * 4, payload[i]);
                }
                qtest_writel(s, 0xB0400200, payload[2]);
                qtest_writel(s, 0xB0400204, payload[3]);
                dma_test_config(s, base, 0, config,
                                0x08000088 | ((9 + dest * 2) << 16));
                qtest_writel(s, ch, 0); /* Each scenario starts a fresh CRC. */
                qtest_writel(s, ch + 4, 0xa5a55a5a);
                qtest_writel(s, ch + 0x18, shadow + 0x100);
                qtest_writel(s, ch + 0x1c, 1U << 23);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0);
                qtest_writel(s, base + 0x1e00, (1U << 16) | (etrl << 4));
                qtest_writel(s, ch + 0x1c, 1U << 31);
                /* Refill the inactive pointer; active pointers/config stay put. */
                qtest_writew(s, ch + 0x18, 0x0200);
                qtest_writel(s, ch + pointer, 0xD8000000);
                qtest_writel(s, ch + 0x14, config + 1);
                g_assert_cmphex(qtest_readl(s, ch + 0x14), ==, config);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 1);
                qtest_writel(s, ch + 0x1c, 1U << 31);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0xc40002);
                g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, shadow);
                g_assert_cmphex(qtest_readl(s, ch + pointer), ==,
                                (dest ? 0xB0480108 : 0xB0400108));
                /* Reprogram buffer 0 while buffer 1 is active. */
                qtest_writel(s, ch + pointer, dest ? 0xB0480300 : 0xB0400100);
                qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 23));
                for (unsigned i = 0; i < 2; i++) {
                    /* Preserve FROZEN to simulate software falling behind. */
                    qtest_writel(s, ch + 0x1c, (1U << 31) | (1U << 23));
                    qtest_clock_step(s, 1000);
                }
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0xc40000);
                g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, shadow + 8);
                g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 1U << 27);
                g_assert_cmpint(!!(qtest_readl(s, errirq) & (1U << 24)), ==, etrl);
                g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 14, ==, 4);
                g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, payload[0]);
                g_assert_cmphex(qtest_readl(s, 0xB0480104), ==, payload[1]);
                g_assert_cmphex(qtest_readl(s, dest ? 0xB0480200 : 0xB0480108),
                                ==, payload[2]);
                g_assert_cmphex(qtest_readl(s, dest ? 0xB0480204 : 0xB048010c),
                                ==, payload[3]);
                g_assert_cmphex(qtest_readl(s, ch), ==, 0x900F18DC);
                g_assert_cmphex(qtest_readl(s, ch + 4), ==, 0xa5a55a5a);
                /* A new request cannot silently restart an exhausted buffer. */
                qtest_writel(s, ch + 0x1c, (1U << 31) | (1U << 23));
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, shadow + 8);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 0);
                qtest_writel(s, ch + 0x1c, (1U << 24) | (1U << 26));
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0x800002);
                qtest_writel(s, ch + 0x1c, (1U << 31) | (1U << 23));
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, dest ? 0xB0480300 : 0xB0480110),
                                ==, payload[dest ? 4 : 0]);
                /* Software can clear FROZEN, but cannot set it again. */
                qtest_writel(s, ch + 0x1c, 0);
                qtest_writel(s, ch + 0x1c, 1U << 23);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 1);
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_double_buffer_software(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4414000, ch = base + 0x2000;

    qtest_writel(s, base, 0);
    for (unsigned dest = 0; dest < 2; dest++) {
        uint32_t shadow = dest ? 0xB0480200 : 0xB0400200;

        qtest_writel(s, base + 0x1e00, 1);
        qtest_clock_step(s, 1000);
        qtest_writel(s, base + 0x104c, 0xff0f0000);
        qtest_memset(s, 0xB0480100, 0, 0x110);
        for (unsigned i = 0; i < 4; i++) {
            qtest_writel(s, 0xB0400100 + i * 4, 0x11223340 + i);
            qtest_writel(s, 0xB0400200 + i * 4, 0xaabbcc00 + i);
        }
        dma_test_config(s, base, 0, 3 | (2U << 21) | (1U << 19) | (1U << 20),
                        0x08000088 | ((8 + dest * 2) << 16));
        qtest_writel(s, ch + 0x18, shadow);
        qtest_writel(s, ch + 0x1c, 1U << 31);
        qtest_writel(s, ch + 0x1c, 1U << 24);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 3);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0xc00003);
        g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0x11223340);
        g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, shadow);
        /* SWB stops the current transaction after its pending transfer. */
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0xc00003);
        qtest_writel(s, ch + 0x1c, (1U << 31) | (1U << 23));
        for (unsigned i = 0; i < 3; i++) {
            qtest_clock_step(s, 1000);
        }
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0xc40000);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 1U << 27);
        for (unsigned i = 0; i < 3; i++) {
            g_assert_cmphex(qtest_readl(s, (dest ? 0xB0480200 : 0xB0480104) +
                                         i * 4), ==,
                            dest ? 0x11223341 + i : 0xaabbcc00 + i);
        }
        qtest_writel(s, ch + 0x1c, (1U << 24) | (1U << 26));
        g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, 0x800003);
        g_assert_cmphex(qtest_readl(s, ch + (dest ? 0xc : 8)), ==,
                        dest ? 0xB0480104 : 0xB0400104);
    }
    qtest_quit(s);
}

static void test_dma_wrap_interrupt(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000, ch = base + 0x2000;
        uint64_t irq = 0xF4432000 + (unit ? 608 : 460) * 4;

        qtest_writel(s, base, 0);
        qtest_writel(s, 0xB0400100, 0x11223344);
        for (unsigned wrap = 1; wrap < 4; wrap++) {
            for (unsigned enable = 0; enable < 4; enable++) {
                uint32_t control = 0x10002288 | (wrap << 20) | (enable << 24);
                uint32_t flags = wrap << 16;

                qtest_writel(s, base + 0x1e00, 1);
                qtest_clock_step(s, 1000);
                dma_test_config(s, base, 0, 3 | (2U << 21), control);
                qtest_writel(s, irq, (1U << 25) | (1U << 28));
                qtest_writel(s, ch + 0x1c, 1U << 31);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, flags | 2);
                g_assert_cmpint(!!(qtest_readl(s, irq) & (1U << 24)), ==,
                                !!(wrap & enable));
                /* CICH preserves wrap flags; a repeated wrap is a new event. */
                qtest_writel(s, ch + 0x1c, 1U << 26);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, flags | 2);
                qtest_writel(s, irq, (1U << 25) | (1U << 28));
                qtest_writel(s, ch + 0x1c, 1U << 31);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==,
                                flags | (1U << 18) | 1);
                g_assert_cmpint(!!(qtest_readl(s, irq) & (1U << 24)), ==,
                                !!(wrap & enable));
                g_assert_false(qtest_readl(s, irq) & (1U << 27));
                /* CWRP preserves completion status. */
                qtest_writel(s, ch + 0x1c, 1U << 25);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, (1U << 18) | 1);
            }
        }
        /* SIT is an independent strobe: no transfer or status-bit mutation. */
        for (unsigned daisy = 0; daisy < 2; daisy++) {
            uint64_t ch1 = ch + 0x20;

            dma_test_config(s, base, 1, 1 | (daisy << 28), 0x88);
            qtest_writel(s, irq + 4, (1U << 25) | (1U << 28));
            qtest_writel(s, ch1 + 0x1c, 1U << 27);
            g_assert_cmphex(qtest_readl(s, ch1 + 0x1c), ==, 0);
            g_assert_true(qtest_readl(s, irq + 4) & (1U << 24));
            qtest_writel(s, ch1 + 0x1c, 1U << 27);
            g_assert_true(qtest_readl(s, irq + 4) & (1U << 27));
            g_assert_cmphex(qtest_readl(s, base + 0x1e04), ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_dma_link_wrap(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4410000, ch = base + 0x2000;
    const uint64_t irq = 0xF4432000 + 460 * 4;

    qtest_writel(s, base, 0);
    qtest_writel(s, 0xB0400100, 0x12345678);
    for (unsigned old = 0; old < 4; old++) {
        for (unsigned next = 0; next < 4; next++) {
            for (unsigned clear = 0; clear < 2; clear++) {
                for (unsigned enable = 0; enable < 4; enable++) {
                    uint32_t status = (next << 16) | (clear << 25);
                    uint32_t expected = (clear ? old & next : next) << 16;

                    qtest_writel(s, base + 0x1e00, 1);
                    qtest_clock_step(s, 1000);
                    dma_test_config(s, base, 0, 1 | (2U << 21),
                                    0x10002288 | (old << 20));
                    qtest_writel(s, ch + 0x1c, 1U << 31);
                    qtest_clock_step(s, 1000);
                    g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, old << 16);
                    dma_test_config(s, base, 0, 1 | (2U << 21), 0x100c0088);
                    qtest_writel(s, ch + 0x18, 0xB0401000);
                    dma_test_tcs(s, 0xB0401000, 0, 0, status, 0);
                    qtest_writel(s, 0xB0401010, 0x88 | (enable << 24));
                    qtest_writel(s, irq, (1U << 25) | (1U << 28));
                    qtest_writel(s, ch + 0x1c, 1U << 31);
                    qtest_clock_step(s, 1000);
                    g_assert_cmphex(qtest_readl(s, ch + 0x1c), ==, expected);
                    g_assert_cmpint(!!(qtest_readl(s, irq) & (1U << 24)), ==,
                                    !clear && !!(next & enable));
                    /* Both wrap causes in one load are one channel event. */
                    g_assert_false(qtest_readl(s, irq) & (1U << 27));
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_time(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t ccu = 0xF0064410;
    uint32_t clock = qtest_readl(s, ccu) & ~0x1f000000U;

    qtest_writel(s, ccu, clock | (2U << 24));
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000;

        g_assert_cmphex(qtest_readl(s, base), ==, 3);
        qtest_writel(s, base, 0);
        qtest_writel(s, base + 0x80, 0);
        qtest_writel(s, base, 1);
    }
    /* TIME runs even while both DMA module clocks are disabled. */
    qtest_clock_step(s, 1000);
    qtest_writel(s, 0xF4410000, 0);
    qtest_writel(s, 0xF4414000, 0);
    for (unsigned ns = 0; ns < 100; ns++) {
        qtest_clock_step(s, 1);
        for (unsigned unit = 0; unit < 2; unit++) {
            g_assert_cmpuint(qtest_readl(s, 0xF4410080 + unit * 0x4000),
                             ==, 50 + (ns + 1) / 20);
        }
    }
    /* Retain the fractional tick across gating, and use the new divider. */
    qtest_clock_step(s, 7);
    qtest_writel(s, ccu, clock);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, 0xF4410080), ==, 55);
    qtest_writel(s, ccu, clock | (2U << 24));
    qtest_clock_step(s, 13);
    g_assert_cmpuint(qtest_readl(s, 0xF4410080), ==, 56);
    qtest_writel(s, ccu, clock | (4U << 24));
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, 0xF4410080), ==, 81);
    qtest_writel(s, ccu, clock | (2U << 24));
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000;

        qtest_writel(s, base + 0x80, 0xfffffff0);
        qtest_clock_step(s, 500);
        g_assert_cmphex(qtest_readl(s, base + 0x80), ==, 9);
        qtest_writeb(s, base + 0x81, 0x12);
        qtest_writew(s, base + 0x82, 0x3456);
        /* TIME is word-only (TC4Dx UM Table 644); rejected partial writes
         * leave both the counter and its fractional phase unchanged. */
        g_assert_cmphex(qtest_readl(s, base + 0x80), ==, 9);
        qtest_writel(s, base + 0x80, 0x34561209);
        qtest_writel(s, base + 0x8c, 2U << 24);
        g_assert_cmphex(qtest_readl(s, base + 0x8c), ==, 0);
        qtest_writel(s, base + 0x8c, 0x12000000);
        g_assert_cmphex(qtest_readl(s, base + 0x8c), ==, 0x02000000);
        /* Configuring SUS alone does not assert the external OCDS input. */
        qtest_clock_step(s, 20);
        g_assert_cmphex(qtest_readl(s, base + 0x80), ==, 0x3456120a);
    }
    qtest_system_reset(s);
    qtest_writel(s, 0xF4410000, 0);
    qtest_writel(s, 0xF4414000, 0);
    g_assert_cmphex(qtest_readl(s, 0xF4410080), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xF4414080), ==, 0);
    qtest_quit(s);
}

/* Seed System-domain timers before resetting Application-domain state. */
static int64_t application_time_setup(QTestState *s, bool gated)
{
    int64_t now;

    qtest_writel(s, 0xf0064200, (1u << 19) | (1u << 16) | 400);
    qtest_writel(s, 0xf0064400, 0x10002); /* fSTM = 200 MHz */
    qtest_writel(s, 0xf0060114, 2u << 24);
    for (unsigned core = 0; core < 6; core++) {
        uint64_t b = CPU_BASE(core);
        uint32_t count = 1000 + core * 100;

        qtest_writeq(s, b + 0x20, 0x100000000ULL + count);
        qtest_writel(s, b + 0x128, 0x000f000f);
        qtest_writel(s, b + 0x120, count + 30);
        qtest_writel(s, b + 0x124, count + 35);
        qtest_writel(s, b + 0x12c, 0x31);
        qtest_writel(s, b + 0x130, 5);
    }
    qtest_writel(s, CPU_BASE(5), 1); /* Local clock disable must survive. */
    for (unsigned unit = 0; unit < 2; unit++) {
        qtest_writel(s, 0xf4410000 + unit * 0x4000, 0);
        qtest_writel(s, 0xf4410080 + unit * 0x4000, 0xffffffe0u + unit);
    }
    now = qtest_clock_step(s, 137); /* Preserve the 2 ns partial tick. */
    if (gated) {
        now = qtest_clock_step(s, 3);
        qtest_writel(s, 0xf0064410,
                     qtest_readl(s, 0xf0064410) & ~0x1f000000u);
        now = qtest_clock_step(s, 1000);
    }
    qtest_writel(s, 0xb0400100, 0x12345678);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, b, 0);
        dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x200c, 0xb0480100 + unit * 4);
        qtest_writel(s, b + 0x201c, 1u << 31);
        g_assert_cmphex(qtest_readl(s, b + 0x1e00) & 8, ==, 8);
    }
    return now;
}

static void application_time_check(QTestState *s, bool gated)
{
    uint32_t ticks = gated ? 28 : 27;

    for (unsigned repeat = 0; repeat < 2; repeat++) {
        qtest_writel(s, 0xf00600c0, 2);
        qtest_qmp_eventwait(s, "RESET");
        for (unsigned core = 0; core < 5; core++) {
            uint64_t b = CPU_BASE(core);
            uint32_t count = 1000 + core * 100;

            g_assert_cmphex(qtest_readq(s, b + 0x20), ==,
                            0x100000000ULL + count + ticks);
            g_assert_cmphex(qtest_readl(s, b + 0x120), ==, count + 30);
            g_assert_cmphex(qtest_readl(s, b + 0x124), ==, count + 35);
            g_assert_cmphex(qtest_readl(s, b + 0x128), ==, 0x000f000f);
            g_assert_cmphex(qtest_readl(s, b + 0x12c), ==, 0x31);
            g_assert_cmphex(qtest_readl(s, b + 0x134), ==, 0);
        }
        g_assert_cmphex(qtest_readl(s, CPU_BASE(5)), ==, 3);
        for (unsigned unit = 0; unit < 2; unit++) {
            uint64_t b = 0xf4410000 + unit * 0x4000;

            g_assert_cmphex(qtest_readl(s, b), ==, 3);
            qtest_writel(s, b, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x80), ==,
                            0xffffffe0u + unit + ticks);
            g_assert_cmphex(qtest_readl(s, b + 0x1800), ==, 0);
            qtest_writel(s, b + 0x1800, 0x10);
            g_assert_cmphex(qtest_readl(s, b + 0x1e00), ==, 0);
            for (unsigned reg = 0; reg < 8; reg++) {
                g_assert_cmphex(qtest_readl(s, b + 0x2000 + reg * 4), ==, 0);
            }
            g_assert_cmphex(qtest_readl(s, 0xb0480100 + unit * 4), ==, 0);
        }
    }
    if (gated) {
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readq(s, CPU_BASE(0) + 0x20), ==, 0x100000404ULL);
        g_assert_cmphex(qtest_readl(s, 0xf4410080), ==, 0xfffffffc);
        qtest_writel(s, 0xf0064410,
                     qtest_readl(s, 0xf0064410) | (2u << 24));
    }
    /* IR is Application-domain, so restore its routing after reset. */
    for (unsigned core = 0; core < 5; core++) {
        uint64_t src = 0xf4432000 + (8 + 16 * core + 2) * 4;
        uint32_t config = (1u << 23) | (core << 12) | 61;

        qtest_writel(s, src, config);
        qtest_writel(s, src + 4, config + 1);
    }
    qtest_clock_step(s, gated ? 9 : 12);
    for (unsigned core = 0; core < 5; core++) {
        uint64_t src = 0xf4432000 + (8 + 16 * core + 2) * 4;

        g_assert_cmphex(qtest_readl(s, src) & (1u << 24), ==, 0);
    }
    qtest_clock_step(s, 1);
    for (unsigned core = 0; core < 5; core++) {
        uint64_t src = 0xf4432000 + (8 + 16 * core + 2) * 4;

        g_assert_cmphex(qtest_readl(s, src) & (1u << 24), ==, 1u << 24);
        g_assert_cmphex(qtest_readl(s, src + 4) & (1u << 24), ==, 0);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x134), ==, 1);
    }
    qtest_clock_step(s, 24);
    for (unsigned core = 0; core < 5; core++) {
        uint64_t src = 0xf4432000 + (8 + 16 * core + 3) * 4;

        g_assert_cmphex(qtest_readl(s, src) & (1u << 24), ==, 0);
    }
    qtest_clock_step(s, 1);
    for (unsigned core = 0; core < 5; core++) {
        uint64_t src = 0xf4432000 + (8 + 16 * core + 3) * 4;

        g_assert_cmphex(qtest_readl(s, src) & (1u << 24), ==, 1u << 24);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x134), ==, 3);
    }
    qtest_writel(s, CPU_BASE(5), 0);
    g_assert_cmphex(qtest_readq(s, CPU_BASE(5) + 0x20), ==, 0x1000005dcULL);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(5) + 0x120), ==, 1530);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmphex(qtest_readl(s, 0xf4410080 + unit * 0x4000), ==, 3 + unit);
        g_assert_cmphex(qtest_readl(s, 0xb0480100 + unit * 4), ==, 0);
    }
    /* A subsequent System Reset must clear the retained timers. */
    qtest_writel(s, 0xf0060114, 1u << 24);
    qtest_writel(s, 0xf00600c0, 2);
    qtest_qmp_eventwait(s, "RESET");
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmphex(qtest_readq(s, CPU_BASE(core) + 0x20), ==, 0);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x12c), ==, 0);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core)), ==, 0);
    }
    qtest_writel(s, 0xf4410000, 0);
    qtest_writel(s, 0xf4414000, 0);
    g_assert_cmphex(qtest_readl(s, 0xf4410080), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xf4414080), ==, 0);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readq(s, CPU_BASE(0) + 0x20), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0xf4410080), ==, 1);
}

static void test_application_time_domains(void)
{
    for (unsigned gated = 0; gated < 2; gated++) {
        QTestState *s = qtest_init("-machine tc4z");

        application_time_setup(s, gated);
        application_time_check(s, gated);
        qtest_quit(s);
    }
}

static void test_dma_timestamp(void)
{
    static const struct {
        unsigned dw, count;
        uint32_t adicr, start, second, stamp, next;
    } cases[] = {
        { 2, 2, 0x88, 0x100, 0x104, 0x108, 0x10c },
        { 2, 2, 0x98, 0x100, 0x108, 0x10c, 0x110 },
        { 2, 2, 0x08, 0x110, 0x10c, 0x108, 0x104 },
        { 1, 2, 0x88, 0x102, 0x104, 0x108, 0x106 },
        { 1, 2, 0x18, 0x110, 0x10c, 0x108, 0x104 },
        { 0, 2, 0x88, 0x102, 0x103, 0x104, 0x10b },
        { 0, 2, 0x08, 0x105, 0x104, 0x100, 0x0fc },
        { 2, 2, 0x203088, 0x100, 0x104, 0x108, 0x100 },
        { 2, 2, 0x203008, 0x104, 0x100, 0x0fc, 0x104 },
        { 0, 2, 0x201088, 0x100, 0x101, 0x104, 0x100 },
        { 0, 2, 0x201008, 0x101, 0x100, 0x0fc, 0x101 },
    };
    QTestState *s = qtest_init("-machine tc4z");
    const uint32_t seed = 0x12345678;

    /* Freeze TIME independently from the move engine for exact sentinels. */
    qtest_writel(s, 0xF0064410,
                 qtest_readl(s, 0xF0064410) & ~0x1f000000U);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000 + unit * 0x4000, ch = base + 0x2000;
        uint64_t irq = 0xF4432000 + (unit ? 608 : 460) * 4;

        qtest_writel(s, base, 0);
        for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
            uint32_t width = 1U << cases[i].dw;
            uint32_t payload_mask = width == 4 ? UINT32_MAX :
                                    (1U << (width * 8)) - 1;

            qtest_memset(s, 0xB04800f0, 0xa5, 0x40);
            qtest_writel(s, 0xB0400100, 0xDEADBEEF);
            qtest_writel(s, 0xB0400100 + width, 0xC0CAC01A);
            dma_test_config(s, base, 0, cases[i].count | (cases[i].dw << 21),
                            cases[i].adicr | (1U << 22) | (1U << 27));
            qtest_writel(s, ch, 0);
            qtest_writel(s, ch + 4, 0);
            qtest_writel(s, ch + 0xc, 0xB0480000 + cases[i].start);
            qtest_writel(s, ch + 0x1c, 1U << 26);
            qtest_writel(s, irq, (1U << 25) | (1U << 28) | 0x400 | 60);
            qtest_writel(s, base + 0x80, seed);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0xB0480000 + cases[i].stamp),
                            ==, 0xa5a5a5a5);
            g_assert_false(qtest_readl(s, irq) & (1U << 24));
            /* The appended value is sampled at completion, not at SCH. */
            qtest_writel(s, base + 0x80, seed + i);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0xB0480000 + cases[i].stamp),
                            ==, seed + i);
            g_assert_cmphex(qtest_readl(s, 0xB0480000 + cases[i].second) &
                            payload_mask, ==, 0xC0CAC01A & payload_mask);
            g_assert_cmphex(qtest_readl(s, ch + 0xc), ==,
                            0xB0480000 + cases[i].next);
            g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x43fff, ==, 1U << 18);
            g_assert_true(qtest_readl(s, irq) & (1U << 24));
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0);
            if (i == 0) {
                /* IEEE CRC of payload only, and of all five bus addresses. */
                g_assert_cmphex(qtest_readl(s, ch), ==, 0x0660F846);
                g_assert_cmphex(qtest_readl(s, ch + 4), ==, 0xF2A14DA9);
            }
        }
        /* Last data word succeeds; timestamp is outside the 5 MiB LMU. */
        qtest_writel(s, 0xB0400100, 0xDEADBEEF);
        dma_test_config(s, base, 0, 1 | (2U << 21), 0x08400088);
        qtest_writel(s, ch, 0);
        qtest_writel(s, ch + 4, 0);
        qtest_writel(s, ch + 0xc, 0xB08FFFFC);
        qtest_writel(s, ch + 0x1c, 1U << 26);
        qtest_writel(s, irq, (1U << 25) | (1U << 28) | 0x400 | 60);
        qtest_writel(s, ch + 0x1c, 1U << 31);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xB08FFFFC), ==, 0xDEADBEEF);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 1U << 17);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x43fff, ==, 1U << 18);
        g_assert_cmphex(qtest_readl(s, ch + 0xc), ==, 0xB0900004);
        g_assert_cmphex(qtest_readl(s, ch), ==, 0x7c9ca35a);
        g_assert_cmphex(qtest_readl(s, ch + 4), ==, 0xecb7fe70);
        g_assert_true(qtest_readl(s, irq) & (1U << 24));
    }
    qtest_quit(s);
}

static void test_dma_pattern(void)
{
    static const struct {
        unsigned width, mode;
        bool decrement;
        uint32_t pattern, first, second;
    } cases[] = {
        { 1, 1, false, 0x000F4430, 0x11, 0x3a },
        { 1, 2, false, 0x0F004430, 0x11, 0x4b },
        { 1, 3, false, 0x0F0F4430, 0x4b, 0x3a },
        { 2, 1, false, 0x00F01230, 0x7777, 0x12a0 },
        { 2, 2, false, 0x0F0F1234, 0x3a99, 0x991b },
        { 2, 2, true,  0x0F0F1234, 0x991a, 0x3b99 },
        { 2, 3, false, 0x0F0F1234, 0x3a99, 0x991b },
        { 2, 3, true,  0x0F0F1234, 0x991a, 0x3b99 },
        { 2, 3, false, 0x0F0F1234, 0x7777, 0x1a3b },
        { 4, 1, false, 0xAABB1234, 0xDEAD9999, 0xFFFF1234 },
        { 4, 2, false, 0xAABB1234, 0x1111FFFF, 0xAABB9876 },
        { 4, 3, false, 0xAABB1234, 0x1111FFFF, 0xAABB1234 },
    };
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000ULL + unit * 0x4000;
        uint64_t ch = base + 0x2000;
        uint64_t src = 0xF4432000ULL + (unit ? 608 : 460) * 4;

        qtest_writel(s, base, 0);
        for (unsigned bank = 0; bank < 2; bank++) {
            for (unsigned n = 0; n < ARRAY_SIZE(cases); n++) {
                unsigned width = cases[n].width;
                unsigned dw = width == 4 ? 2 : width == 2 ? 1 : 0;
                int step = cases[n].decrement ? -(int)width : width;
                uint8_t first[4], second[4], actual[8], expected[8];

                qtest_writel(s, base + 0x1e00, 1);
                qtest_clock_step(s, 1000);
                dma_test_config(s, base, 0,
                    4 | (dw << 21) | (1U << 19) | (1U << 20) |
                    ((cases[n].mode | (bank << 2)) << 24),
                    cases[n].decrement ? 0x80 : 0x88);
                qtest_writel(s, ch + 8, 0xB0400200);
                qtest_writel(s, base + 0x1038 + bank * 4, cases[n].pattern);
                stl_le_p(first, cases[n].first);
                stl_le_p(second, cases[n].second);
                memcpy(expected, first, width);
                memcpy(expected + width, second, width);
                qtest_memwrite(s, 0xB0400200, first, width);
                qtest_memwrite(s, 0xB0400200 + step, second, width);
                qtest_memset(s, 0xB0480100, 0xCC, 16);
                qtest_writel(s, src, (1U << 25) | (1U << 28));
                qtest_writel(s, base + 0x1e00, 1U << 16);
                qtest_writel(s, ch + 0x1c, 1U << 31);
                qtest_clock_step_next(s);
                g_assert_false(qtest_readl(s, ch + 0x1c) & (1U << 19));
                qtest_clock_step_next(s);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0xc3fff, ==,
                                (1U << 19) | 2);
                g_assert_cmphex(qtest_readl(s, base + 0x1e00) & 10, ==, 0);
                g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xB0400200 + 2 * step);
                g_assert_cmphex(qtest_readl(s, ch + 0xc), ==, 0xB0480100 + 2 * width);
                qtest_memread(s, 0xB0480100, actual, width * 2);
                g_assert_cmpmem(actual, width * 2, expected, width * 2);
                g_assert_cmphex(qtest_readb(s, 0xB0480100 + 2 * width), ==, 0xCC);
                g_assert_true(qtest_readl(s, src) & (1U << 24));
                qtest_clock_step(s, 10000);
                g_assert_cmphex(qtest_readb(s, 0xB0480100 + 2 * width), ==, 0xCC);
                qtest_writel(s, ch + 0x1c, 1U << 26);
                g_assert_false(qtest_readl(s, ch + 0x1c) & (1U << 19));
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_pattern_edges(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4410000, ch = base + 0x2000;
    const uint64_t src = 0xF4432000 + 460 * 4;
    uint32_t cfg = 4 | (1U << 19) | (1U << 20);

    qtest_writel(s, base, 0);
    qtest_writel(s, 0xB0400100, 0x44332211);
    for (unsigned select = 0; select <= 4; select += 4) {
        dma_test_config(s, base, 0, cfg | (select << 24), 0x88);
        qtest_writel(s, base + 0x1038 + select, 0x11);
        qtest_writel(s, base + 0x1e00, 1U << 16);
        qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0x44332211);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0xc3fff, ==, 1U << 18);
        g_assert_true(qtest_readl(s, base + 0x1e00) & 2);
    }
    /* No match must reach the normal transaction boundary with HTRE retained. */
    dma_test_config(s, base, 0, cfg | (1U << 24), 0x88);
    qtest_writel(s, base + 0x1038, 0xaa);
    qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0xc3fff, ==, 1U << 18);
    g_assert_true(qtest_readl(s, base + 0x1e00) & 2);

    /* An early match must not consume a pending read-only shadow address. */
    dma_test_config(s, base, 0, cfg | (1U << 24), 0x00010088);
    qtest_writel(s, base + 0x1038, 0x22);
    qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
    qtest_writel(s, ch + 8, 0xB0400200);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xB0400102);
    g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, 0xB0400200);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0xc3fff, ==, (1U << 19) | 2);

    qtest_writel(s, base + 0x1e00, 1);
    qtest_clock_step(s, 1000);
    /* A nonmatching intervening byte clears the saved sequence comparison. */
    qtest_writel(s, 0xB0400100, 0x66305544);
    dma_test_config(s, base, 0, cfg | (3U << 24), 0x88);
    qtest_writel(s, base + 0x1038, 0x4430);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0xcbfff, ==, 1U << 18);

    /* A read bus error does not perform a comparison or overwrite LXO. */
    dma_test_config(s, base, 0, 4 | (3U << 24), 0x88);
    qtest_writel(s, src, (1U << 25) | (1U << 28));
    qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
    qtest_clock_step_next(s);
    g_assert_true(qtest_readl(s, ch + 0x1c) & (1U << 15));
    qtest_writel(s, ch + 8, 0xD8000000);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step_next(s);
    g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 1U << 16);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0xcbfff, ==, (1U << 15) | 2);
    g_assert_false(qtest_readl(s, src) & (1U << 24));
    /* The next successful read can match using the retained comparison. */
    qtest_writel(s, ch + 8, 0xB0400102);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step_next(s);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0xcbfff, ==, (1U << 19) | 1);
    g_assert_true(qtest_readl(s, src) & (1U << 24));
    g_assert_cmphex(qtest_readb(s, 0xB0480102), ==, 0x30);

    /* Pattern registers are partition-local, not global to the instance. */
    qtest_writel(s, base + 0x1e00, 1);
    qtest_clock_step(s, 1000);
    qtest_writel(s, base + 0x104c, UINT32_MAX);
    dma_test_config(s, base, 0, 1 | (1U << 24), 0x88);
    qtest_writel(s, base + 0x1800, 0);
    qtest_writel(s, base + 0x1800, 0x11);
    qtest_writel(s, base + 0x10b0, 0x80000000);
    qtest_writel(s, base + 0x1038, 0x44);
    qtest_writel(s, base + 0x10b8, 0x55);
    qtest_writel(s, ch + 0x1c, 1U << 31);
    qtest_clock_step_next(s);
    g_assert_false(qtest_readl(s, ch + 0x1c) & (1U << 19));
    qtest_writel(s, ch + 8, 0xB0400100);
    qtest_writel(s, base + 0x10b8, 0x44);
    qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
    qtest_clock_step_next(s);
    /* On the final transfer both completion and pattern status are set. */
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0xc3fff, ==, 0xc0000);
    qtest_quit(s);
}

static void test_dma_daisy_chain(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000ULL + unit * 0x4000;
        uint64_t irqbase = 0xF4432000ULL + (unit ? 608 : 460) * 4;
        uint64_t errsrc = 0xF4432000ULL + (unit ? 588 : 440) * 4;
        uint64_t head = base + 0x2060;
        uint64_t inputsrc = 0xF4432000 + 280 * 4;

        qtest_writel(s, base, 0);
        for (unsigned interrupts = 0; interrupts < 2; interrupts++) {
            qtest_memset(s, 0xB0480100, 0, 20);
            qtest_writel(s, 0xB0480100, 0x76543210);
            for (unsigned c = 0; c < 4; c++) {
                uint64_t ch = base + 0x2000 + c * 32;
                uint32_t address = 0xB0480100 + (3 - c) * 4;

                dma_test_config(s, base, c, 1 | (2U << 21) | (1U << 28),
                                0x88 | (interrupts << 27));
                qtest_writel(s, ch + 8, address);
                qtest_writel(s, ch + 0xc, address + 4);
                qtest_writel(s, ch + 0x1c, 1U << 26);
                qtest_writel(s, irqbase + c * 4, (1U << 25) | (1U << 28));
                /* Only the head needs HTRE for an IR hardware request. */
                g_assert_false(qtest_readl(s, base + 0x1e00 + c * 4) & 2);
            }
            qtest_writel(s, base + 0x1e0c, 1U << 16);
            qtest_writel(s, inputsrc, (1U << 23) | ((7 + unit) << 12) |
                                      3 | (1U << 26));
            /* IR acceptance loads the head; the transfer has its own clock
             * interval, just like the following internal daisy requests. */
            qtest_clock_step_next(s);
            g_assert_false(qtest_readl(s, inputsrc) & (1U << 24));
            g_assert_cmphex(qtest_readl(s, 0xB0480104), ==, 0);
            for (unsigned c = 4; c-- > 0;) {
                qtest_clock_step_next(s);
                g_assert_cmphex(qtest_readl(s, 0xB0480104 + (3 - c) * 4), ==,
                                0x76543210);
                g_assert_true(qtest_readl(s, base + 0x201c + c * 32) &
                              (1U << 18));
                g_assert_cmphex(qtest_readl(s, irqbase + c * 4) & (1U << 24), ==,
                                !c && interrupts ? 1U << 24 : 0);
            }
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0);
        }
        for (unsigned etrl = 0; etrl < 2; etrl++) {
            for (unsigned hrr = 0; hrr < 2; hrr++) {
                dma_test_config(s, base, 3, 1 | (2U << 21) | (1U << 28),
                                0x08000088);
                qtest_writel(s, base + 0x1808, hrr ? 0x11 : 0);
                qtest_writel(s, base + 0x104c, UINT32_MAX);
                qtest_writel(s, errsrc, (1U << 25) | (1U << 28));
                qtest_writel(s, base + 0x1e0c, (etrl << 4) | (1U << 16) |
                                              (1U << 18));
                qtest_writel(s, head + 0x1c, (1U << 26) | (1U << 31));
                qtest_clock_step_next(s);
                g_assert_cmphex(qtest_readl(s, base + 0x1048), ==,
                                (1U << 30) | 3);
                g_assert_cmphex(qtest_readl(s, base + 0x1e0c) & 6, ==, 4);
                g_assert_false(qtest_readl(s, base + 0x1e08) & 8);
                g_assert_cmphex(qtest_readl(s, errsrc) & (1U << 24), ==,
                                etrl ? 1U << 24 : 0);
            }
        }
        /* Busy lower channel reports CBTRLER on that channel, not DCTRLER. */
        qtest_writel(s, base + 0x104c, UINT32_MAX);
        /* The preceding case left channel 2 assigned to RP1. Table 640
         * requires releasing that assignment before moving it back to RP0. */
        qtest_writel(s, base + 0x1808, 0);
        dma_test_config(s, base, 2, 2 | (2U << 21), 0x08000088);
        g_assert_cmphex(qtest_readl(s, base + 0x1808), ==, 0x10);
        qtest_writel(s, base + 0x1e08, (1U << 8) | (1U << 4));
        qtest_writel(s, base + 0x205c, 1U << 31);
        dma_test_config(s, base, 3, 1 | (2U << 21) | (1U << 28), 0x08000088);
        qtest_writel(s, head + 0x1c, (1U << 26) | (1U << 31));
        qtest_clock_step_next(s);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, (1U << 28) | 2);
        g_assert_true(qtest_readl(s, base + 0x1e08) & 4);
        qtest_writel(s, base + 0x1e08, (1U << 24) | 1);
        qtest_clock_step_next(s);
    }
    qtest_quit(s);
}

static void test_dma_interrupt_control(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4410000, ch = base + 0x2000;
    const uint64_t src = 0xF4432000 + 460 * 4;

    qtest_writel(s, base, 0);
    for (unsigned mode = 0; mode < 4; mode++) {
        for (unsigned threshold = 0; threshold <= 1; threshold++) {
            dma_test_config(s, base, 0, 3 | (2U << 21),
                            0x88 | (mode << 26) | (threshold << 28));
            for (unsigned remaining = 2; ; remaining--) {
                bool flag = (mode & 1) || remaining == threshold;
                qtest_writel(s, ch + 0x1c, 1U << 26);
                qtest_writel(s, src, (1U << 25) | (1U << 28));
                qtest_writel(s, ch + 0x1c, 1U << 31);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, ch + 0x1c) & (1U << 18), ==,
                                flag ? 1U << 18 : 0);
                g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==,
                                flag && (mode & 2) ? 1U << 24 : 0);
                if (!remaining) {
                    break;
                }
            }
        }
    }
    /* A sticky ICH never suppresses a later transfer event after IR ack. */
    dma_test_config(s, base, 0, 3 | (2U << 21), 0x0c000088);
    qtest_writel(s, ch + 0x1c, 1U << 26);
    for (unsigned i = 0; i < 3; i++) {
        qtest_writel(s, src, (1U << 25) | (1U << 28));
        qtest_writel(s, ch + 0x1c, 1U << 31);
        qtest_clock_step(s, 1000);
        g_assert_true(qtest_readl(s, ch + 0x1c) & (1U << 18));
        g_assert_true(qtest_readl(s, src) & (1U << 24));
        g_assert_false(qtest_readl(s, src) & (1U << 27));
    }
    qtest_quit(s);
}

static void test_dma_shadow(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const unsigned modes[] = { 1, 2, 5, 6 };

    for (unsigned i = 0; i < 32; i++) {
        qtest_writel(s, 0xB0400100 + i * 4, 0x11110000 + i);
        qtest_writel(s, 0xB0400200 + i * 4, 0x22220000 + i);
    }
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000ULL + unit * 0x4000;
        uint64_t ch = base + 0x2000;

        qtest_writel(s, base, 0);
        for (unsigned n = 0; n < ARRAY_SIZE(modes); n++) {
            unsigned mode = modes[n];
            bool readonly = mode < 4, source = mode & 1;
            uint64_t selected = ch + (source ? 8 : 0xc);
            uint32_t first = source ? 0xB0400100 : 0xB0480100;
            uint32_t next = first + 0x100;
            uint32_t cfg = 2 | (2U << 21) | (1U << 20);
            uint64_t first_output = !readonly && !source ? next : 0xB0480100;
            uint64_t next_output = source ? 0xB0480108 : next + 0x40;
            uint32_t first_data = !readonly && source ? 0x22220000 : 0x11110000;
            uint32_t next_data = source ? 0x22220010 : 0x11110002;

            qtest_writel(s, base + 0x1e00, 1);
            qtest_clock_step(s, 1000);
            qtest_writel(s, base + 0x104c, UINT32_MAX);
            qtest_memset(s, 0xB0480100, 0, 0x180);
            dma_test_config(s, base, 0, cfg, 0x08000088 | (mode << 16));
            qtest_writel(s, base + 0x1e00, 1U << 16);
            if (!readonly) {
                qtest_writel(s, ch + 0x18, next);
            }
            qtest_writel(s, ch + 0x1c, 1U << 31);
            g_assert_cmphex(qtest_readl(s, selected), ==, readonly ? first : next);
            /* Preload the next transaction while this request is pending. */
            qtest_writel(s, readonly ? selected : ch + 0x18, next + 0x40);
            qtest_writel(s, ch + 0x14, (cfg & ~0x3fffU) | 3);
            g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 2);
            g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, next + 0x40);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 1);
            if (readonly) {
                qtest_writel(s, selected, next + 0x44);
                qtest_writeb(s, selected, 0x40); /* Lane write into SHADR. */
                qtest_writel(s, ch + 0x18, 0xDEADBEEF);
                g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, next + 0x40);
                g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 1U << 19);
                g_assert_false(qtest_readl(s, base + 0x1e00) & 2);
                g_assert_true(qtest_readl(s, 0xF4432000 +
                              (unit ? 588 : 440) * 4) & (1U << 24));
                qtest_writel(s, base + 0x104c, 1U << 19);
            }
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, first_output), ==, first_data);
            g_assert_cmphex(qtest_readl(s, first_output + 4), ==, first_data + 1);
            g_assert_cmphex(qtest_readl(s, selected), ==,
                            readonly ? next + 0x40 : next + 8);
            g_assert_cmphex(qtest_readl(s, ch + 0x18), ==,
                            readonly ? 0 : next + 0x40);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            g_assert_cmphex(qtest_readl(s, selected), ==, next + 0x40);
            g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 3);
            if (!readonly) {
                qtest_writel(s, ch + 0x18, 0); /* Disable subsequent reload. */
            }
            for (unsigned i = 0; i < 3; i++) {
                if (i) {
                    qtest_writel(s, ch + 0x1c, 1U << 31);
                }
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, next_output + i * 4), ==,
                                next_data + i);
            }
            g_assert_cmphex(qtest_readl(s, selected), ==,
                            readonly ? 0 : next + 0x4c);
            g_assert_cmphex(qtest_readl(s, ch + 0x18), ==, 0);
            qtest_writel(s, ch + 0x1c, 1U << 31);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==,
                            readonly ? 1U << (source ? 16 : 17) : 0);
        }
    }
    qtest_quit(s);
}

static void test_dma_ir_requests(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xF4410000ULL + unit * 0x4000;
        unsigned channel = unit ? 63 : 127;
        uint64_t ch = base + 0x2000 + channel * 0x20;
        uint64_t tsr = base + 0x1e00 + channel * 4;
        uint64_t src = 0xF4432000ULL + (280 + unit) * 4;
        uint64_t lasr = 0xF4430C20ULL + (7 + unit) * 0x34;
        uint32_t config = (1U << 23) | ((7 + unit) << 12) | channel;

        qtest_writel(s, base, 0);
        qtest_writel(s, 0xB0400100, 0xAABBCCDD);
        qtest_writel(s, 0xB0480100, 0);
        dma_test_config(s, base, channel, 1 | (2U << 21), 0x08000088);
        qtest_writel(s, tsr, 1U << 16);
        qtest_writel(s, src, config | (1U << 26));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0xAABBCCDD);
        g_assert_false(qtest_readl(s, src) & (1U << 24));
        g_assert_cmphex(qtest_readl(s, lasr) & 0xff, ==, channel);
        g_assert_cmphex((qtest_readl(s, lasr) >> 16) & 0x7ff, ==, 280 + unit);
        g_assert_cmphex(qtest_readl(s, tsr) & 10, ==, 0);

        /* CS mismatch is acknowledged without moving data or consuming HTRE. */
        dma_test_config(s, base, channel, 1 | (2U << 21), 0x08000088);
        qtest_writel(s, 0xB0480100, 0);
        qtest_writel(s, tsr, 1U << 16);
        qtest_writel(s, src, config | (1U << 11) | (1U << 26));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0);
        g_assert_false(qtest_readl(s, src) & (1U << 24));
        g_assert_true(qtest_readl(s, tsr) & 2);
        qtest_writel(s, base + 0x1030, 0x80000002);
        /* CSEN is reset-clear; an ordinary owner cannot create a CS RP. */
        g_assert_cmphex(qtest_readl(s, base + 0x1030), ==, 0x80000000);
        qtest_writel(s, src, config | (1U << 11) | (1U << 26));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0);
        g_assert_true(qtest_readl(s, tsr) & 2);
        qtest_writel(s, src, config | (1U << 26));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0xAABBCCDD);

        /* A disabled-channel request records CDTRLER only when enabled. */
        qtest_writel(s, base + 0x1044, 0);
        qtest_writel(s, src, config | (1U << 26));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, 0);
        qtest_writel(s, base + 0x1044, 1U << 29);
        qtest_writel(s, tsr, 1U << 4);
        qtest_writel(s, src, config | (1U << 26));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, (1U << 29) | channel);
        g_assert_true(qtest_readl(s, tsr) & 4);
        g_assert_true(qtest_readl(s, 0xF4432000 + (unit ? 588 : 440) * 4) &
                      (1U << 24));
        qtest_writel(s, base + 0x104c, 1U << 29);
        /* Invalid channel requests are acknowledged and ignored. */
        qtest_writel(s, src, (config & ~0xffU) | 255 | (1U << 26));
        qtest_clock_step(s, 1000);
        g_assert_false(qtest_readl(s, src) & (1U << 24));
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, channel);
        g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 0);
    }
    qtest_quit(s);
}

static void qspi_test_clock(QTestState *s)
{
    /* These timing fixtures step one QSPI event at a time. They take over
     * the Boot Firmware watchdogs just as a standalone application must. */
    wtu_config(s, 0, 0xfffc0001);
    wtu_config(s, 7, 0xfffc0001);
    uint32_t ccu = qtest_readl(s, 0xF0064420);
    qtest_writel(s, 0xF0064420, (ccu & ~0x3f0000U) | 0x110000);
}

static uint32_t qspi_bus_read(QTestState *s, uint64_t addr, unsigned size)
{
    uint64_t value;
    MemTxAttrs attrs = { .requester_id = 0, .pid = 0x81 };

    /* FIFO timing fixtures need an ordinary bus read, not Cerberus inspection.
     * This supplies CPU0 attributes without executing a CPU or advancing time. */
    g_assert_cmphex(qtest_read_attrs(s, addr, size, attrs, &value), ==, MEMTX_OK);
    return value;
}

static void qspi_wait_rx(QTestState *s, uint64_t base, unsigned count)
{
    /* Other controllers may generate periodic EXPECT events. Wait for this
     * FIFO, bounded by one millisecond of virtual time, not an event count. */
    for (unsigned i = 0; i < 1000 &&
         ((qtest_readl(s, base + 0x140) >> 20) & 15) < count; i++) {
        qtest_clock_step(s, 1000);
    }
    g_assert_cmpuint((qtest_readl(s, base + 0x140) >> 20) & 15, >=, count);
}

static void test_qspi_control(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    for (unsigned i = 0; i < 8; i++) {
        uint64_t base = 0xF4401000ULL + i * 0x200;
        g_assert_cmphex(qtest_readb(s, base), ==, 3);
        qtest_writel(s, base + 0x20, 0xc);
        qtest_writel(s, base + 0x20, 9);
        g_assert_cmphex(qtest_readl(s, base + 0x20), ==, 1);
        qtest_writel(s, base + 0x104, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0x104), ==, 0x7777);
        qtest_writel(s, base + 0x148, 0xa55aa55a);
        qtest_writel(s, base + 0xc, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
        qtest_writel(s, base + 0x10, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
        qtest_writeb(s, base, 0);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x148), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x110), ==, 0x000f30ff);
        g_assert_cmphex(qtest_readl(s, base + 0x20), ==, 1);
        qtest_writel(s, base + 0x14, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 1);
        qtest_writel(s, base + 0x10, 1U << 31);
        g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0xc), ==, 0);
    }
    qtest_quit(s);
}

static void test_qspi_kernel_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned n = 0; n < 8; n++) {
        uint64_t b = 0xf4401000ULL + n * 0x200;

        qtest_writel(s, b + 0x20, 0xc);
        qtest_writel(s, b + 0x20, 9);
        qtest_writel(s, b + 0xc, 0xf01);
        qtest_writel(s, b + 0x10, 1);
        qtest_clock_step(s, 1000); /* CLC disabled: request must remain pending. */
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
        qtest_writel(s, b, 0);
        qtest_clock_step(s, 79);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf00);
        g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 1);

        /* A previous status bit must not block a new reset request. */
        qtest_writel(s, b + 0x148, 0xa55aa55a);
        qtest_writel(s, b + 0x10, 1);
        qtest_writel(s, b + 0xc, 0xf01);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, b + 0x148), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf00);
        g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);

        /* STATCLR only clears status; it cannot cancel either request bit. */
        qtest_writel(s, b + 0xc, 0xf01);
        qtest_writel(s, b + 0x10, 1u << 31);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf01);
        g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
        qtest_writel(s, b + 0x148, 0x12345678);
        qtest_writel(s, b + 0x10, 1);
        qtest_clock_step(s, 40);
        qtest_writel(s, b + 0x10, 1u << 31);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf01);
        g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 1);
        qtest_clock_step(s, 40);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0xf00);
        g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x148), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 1);
    }
    qtest_quit(s);
}

static void test_qspi_loopback(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4401800, src = 0xF44324B0;
    uint32_t global = 0x21004000, ccu;
    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x120, 0x540);
    qtest_writel(s, base + 0x114, 0x5a001600);
    qtest_writel(s, base + 0x148, 1U << 16);
    qtest_writel(s, src + 4, 0x440);
    qtest_writel(s, src + 12, 0x441);
    qtest_writel(s, base + 0x15c, 1 | (7U << 23) | (1U << 21));
    qtest_writeb(s, base + 0x160, 0xa6);
    qtest_writel(s, base + 0x110, global);
    qtest_clock_step(s, 1);
    g_assert_cmphex((qtest_readl(s, base + 0x140) >> 20) & 15, ==, 0);
    /* Clock gating during an active word preserves the queued payload. */
    ccu = qtest_readl(s, 0xF0064420);
    qtest_writel(s, 0xF0064420, ccu & ~0xf0000U);
    qtest_clock_step(s, 100000);
    g_assert_cmphex((qtest_readl(s, base + 0x140) >> 20) & 15, ==, 0);
    qtest_writel(s, 0xF0064420, ccu);
    qtest_clock_step(s, 100000);
    g_assert_cmphex((qtest_readl(s, base + 0x140) >> 20) & 15, ==, 1);
    g_assert_true(qtest_readl(s, src + 4) & (1U << 24));
    g_assert_true(qtest_readl(s, src + 12) & (1U << 24));
    g_assert_cmphex(qtest_readl(s, base + 0x1a0), ==, 0xa6);
    g_assert_cmphex(qtest_readl(s, base + 0x1a0), ==, 0xa6);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 1), ==, 0xa6);
    g_assert_cmphex((qtest_readl(s, base + 0x140) >> 20) & 15, ==, 0);
    qtest_writel(s, base + 0x150, 0x9fff);
    qtest_writel(s, src + 4, 0x440 | (1U << 25));
    qtest_writel(s, src + 12, 0x441 | (1U << 25));
    g_assert_false(qtest_readl(s, src + 4) & (1U << 24));
    /* Queue different 16/32-bit frames and select independent RX aliases. */
    qtest_writel(s, base + 0x15c, 1 | (15U << 23));
    qtest_writew(s, base + 0x164, 0xbeef);
    qtest_writel(s, base + 0x15c, 1 | (31U << 23));
    qtest_writel(s, base + 0x168, 0x1234abcd);
    qtest_clock_step(s, 100000);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qspi_bus_read(s, base + 0x184, 2), ==, 0xbeef);
    g_assert_cmphex(qspi_bus_read(s, base + 0x19c, 4), ==, 0x1234abcd);
    /* Reset a word in progress; it must never appear in RX. */
    qtest_writel(s, base + 0x160, 0xdeadbeef);
    qtest_writel(s, base + 0x110, global | (1U << 30));
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, base + 0x140), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x110), ==, global);
    qtest_quit(s);
}

static void test_qspi_fifo_errors(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4401000;
    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x114, 0x500001ff);
    qtest_writel(s, base + 0x15c, 1 | (7U << 23));
    for (unsigned i = 0; i < 8; i++) {
        qtest_writeb(s, base + 0x160, 0x40 + i);
    }
    g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xf0008, ==, 0x80008);
    qtest_writel(s, base + 0x110, 0x21004000);
    for (unsigned i = 0; i < 7; i++) {
        qtest_clock_step(s, 100000);
    }
    for (unsigned i = 0; i < 7; i++) {
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 1), ==, 0x40 + i);
    }
    qtest_readl(s, base + 0x1a0); /* Debug reads do not raise underflow. */
    g_assert_false(qtest_readl(s, base + 0x140) & 0x40);
    qspi_bus_read(s, base + 0x180, 4);
    g_assert_true(qtest_readl(s, base + 0x140) & 0x40);
    qtest_writel(s, base + 0x150, 0x9fff);
    for (unsigned i = 0; i < 9; i++) {
        qtest_writeb(s, base + 0x160, i);
        qtest_clock_step(s, 100000);
    }
    g_assert_cmphex((qtest_readl(s, base + 0x140) >> 20) & 15, ==, 8);
    g_assert_true(qtest_readl(s, base + 0x140) & 0x20);
    qtest_writel(s, base + 0x110, 0x61004000);
    qtest_clock_step(s, 10000);
    /* Missing next data in a continuous frame expires EXPECT. */
    qtest_writel(s, base + 0x15c, 7U << 23);
    qtest_writel(s, base + 0x160, 0x55);
    qtest_clock_step_next(s);
    g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, 6);
    qtest_clock_step(s, 100000);
    g_assert_true(qtest_readl(s, base + 0x140) & 0x80);
    /* Unsupported parity must not silently complete as an ordinary word. */
    qtest_writel(s, base + 0x110, 0x61004000);
    qtest_clock_step(s, 10000);
    qtest_writel(s, base + 0x120, 0x5450);
    qtest_writel(s, base + 0x15c, (7U << 23) | 1);
    qtest_writel(s, base + 0x160, 0xabcdef);
    qtest_clock_step(s, 100000);
    g_assert_true(qtest_readl(s, base + 0x140) & 2);
    g_assert_cmphex((qtest_readl(s, base + 0x140) >> 20) & 15, ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base + 0x140), ==, 0);
    qtest_quit(s);
}

static void test_qspi_fifo_irq_modes(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4401000;
    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    for (unsigned mode = 0; mode < 4; mode++) {
        /* In PAUSE, test interrupts caused by software writes to TXFIFO. */
        qtest_writel(s, base + 0x110, 0x60004000);
        qtest_clock_step(s, 10000);
        qtest_writel(s, base + 0x114, (mode << 28) | (3U << 16));
        for (unsigned count = 1; count <= 8; count++) {
            qtest_writel(s, base + 0x150, 0x200);
            qtest_writel(s, base + 0x160, count);
            bool expected = mode == 1 ? count < 8 : mode == 3 && count < 4;
            g_assert_cmpint(!!(qtest_readl(s, base + 0x140) & 0x200), ==,
                            expected);
        }
        qtest_writel(s, base + 0x110, 0x60004000);
        qtest_clock_step(s, 10000);
        qtest_writel(s, base + 0x114, (mode << 30) | (2U << 19));
        qtest_writel(s, base + 0x15c, (7U << 23) | 1);
        qtest_writel(s, base + 0x110, 0x21004000);
        for (unsigned count = 1; count <= 4; count++) {
            qtest_writel(s, base + 0x150, 0x400);
            qtest_writel(s, base + 0x160, count);
            qtest_clock_step_next(s);
            bool expected = mode == 0 ? count >= 2 :
                            mode == 1 ? count == 1 : count == 3;
            g_assert_cmpint(!!(qtest_readl(s, base + 0x140) & 0x400), ==,
                            expected);
        }
        for (unsigned count = 4; count > 0; count--) {
            qtest_writel(s, base + 0x150, 0x400);
            g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 5 - count);
            bool expected = mode == 1 ? count > 1 : mode == 3 && count > 3;
            g_assert_cmpint(!!(qtest_readl(s, base + 0x140) & 0x400), ==,
                            expected);
        }
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, UINT32_MAX);
    }
    qtest_quit(s);
}

static void test_qspi_event_requests(void)
{
    static const uint32_t events[] = { 0x200, 0x400, 1, 0x800, 0x8000 };
    QTestState *s = qtest_init("-machine tc4z");

    qspi_test_clock(s);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t base = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (280 + unit * 5) * 4;

        qtest_writel(s, base, 0);
        qtest_writel(s, base + 0x110, 0x21004000);
        for (unsigned line = 0; line < ARRAY_SIZE(events); line++) {
            uint32_t event = events[line];
            uint64_t node = src + line * 4;

            qtest_writel(s, base + 0x114, 0);
            qtest_writel(s, base + 0x150, 0x9fff);
            qtest_writel(s, node, 1U << 25); /* CLRR */
            qtest_writel(s, base + 0x140, event);
            g_assert_true(qtest_readl(s, base + 0x140) & event);
            g_assert_false(qtest_readl(s, node) & (1U << 24));
            /* Enabling an old event flag must not replay its request. */
            qtest_writel(s, base + 0x114, event);
            g_assert_false(qtest_readl(s, node) & (1U << 24));
            for (unsigned repeat = 0; repeat < 2; repeat++) {
                qtest_writel(s, base + 0x140, event);
                g_assert_true(qtest_readl(s, node) & (1U << 24));
                qtest_writel(s, node, 1U << 25);
                g_assert_true(qtest_readl(s, base + 0x140) & event);
                qtest_writel(s, base + 0x114, 0);
                qtest_writel(s, base + 0x114, event);
                g_assert_false(qtest_readl(s, node) & (1U << 24));
            }
        }
        qtest_writel(s, base + 0x114, 0);
        for (unsigned bit = 16; bit <= 20; bit += 4) {
            uint32_t enable = 1U << bit, flag = enable << 1;

            qtest_writel(s, src + 16, 1U << 25);
            qtest_writel(s, base + 0x1b8, enable << 3); /* SETIBL/SETIAL */
            g_assert_true(qtest_readl(s, base + 0x1b8) & flag);
            qtest_writel(s, base + 0x1b8, enable);
            g_assert_false(qtest_readl(s, src + 16) & (1U << 24));
            for (unsigned repeat = 0; repeat < 2; repeat++) {
                qtest_writel(s, base + 0x1b8, enable | (enable << 3));
                g_assert_true(qtest_readl(s, src + 16) & (1U << 24));
                qtest_writel(s, src + 16, 1U << 25);
            }
            qtest_writel(s, base + 0x1b8, enable << 2); /* CLRI[B/A]L */
        }
    }
    qtest_quit(s);
}

static void test_qspi_dma_reenable(void)
{
    for (unsigned unit = 0; unit < 8; unit++) {
        QTestState *s = qtest_init("-machine tc4z");
        uint64_t base = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (281 + unit * 5) * 4;
        uint64_t dma = 0xf4410000, ch = dma + 0x2000;

        qspi_test_clock(s);
        qtest_writel(s, dma, 0);
        dma_test_config(s, dma, 0, 1, 0x00100088);
        qtest_writel(s, ch + 8, base + 0x180);
        /* One 16-bit move per request, continuous transactions. */
        qtest_writel(s, ch + 0x14, 0x00300001);
        qtest_writel(s, 0xb0480100, 0xa5a5a5a5);
        qtest_writel(s, dma + 0x1e00, 1U << 16);
        qtest_writel(s, src, (1U << 23) | (7U << 12));
        qtest_writel(s, base, 0);
        qtest_writel(s, base + 0x114, 0x40000400);
        qtest_writel(s, base + 0x120, 0);
        qtest_writel(s, base + 0x15c, 1 | (15U << 23));
        qtest_writel(s, base + 0x110, 0x21004000);
        qtest_writel(s, base + 0x160, 0x1234);
        qtest_clock_step(s, 100000);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0xa5a51234);
        g_assert_true(qtest_readl(s, base + 0x140) & 0x400);
        qtest_writel(s, base + 0x114, 0x40000000);
        qtest_writel(s, base + 0x114, 0x40000400);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x40, ==, 0);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0xa5a51234);
        g_assert_false(qtest_readl(s, src) & (1U << 24));
        qtest_writel(s, base + 0x160, 0x5678);
        qtest_clock_step(s, 100000);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x56781234);
        g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xff, ==, 0);
        qtest_quit(s);
    }
}

static void test_qspi_dma_receive(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t qspi = 0xF4401000, dma = 0xF4410000;
    const uint64_t ch = dma + 0x2000;
    const uint64_t rxsrc = 0xF4432000 + 281 * 4;

    qspi_test_clock(s);
    qtest_writel(s, dma, 0);
    dma_test_config(s, dma, 0, 4, 0x08100088);
    qtest_writel(s, ch + 8, qspi + 0x180);
    qtest_writel(s, dma + 0x1e00, 1U << 16);
    qtest_writel(s, rxsrc, (1U << 23) | (7U << 12));
    qtest_writel(s, qspi, 0);
    qtest_writel(s, qspi + 0x114, 0x40000400);
    qtest_writel(s, qspi + 0x15c, 1 | (7U << 23));
    qtest_writel(s, qspi + 0x110, 0x21004000);
    for (unsigned i = 0; i < 4; i++) {
        qtest_writeb(s, qspi + 0x160, 0x41 + i);
        qtest_clock_step(s, 100000);
        qtest_clock_step(s, 1000);
    }
    g_assert_cmphex(qtest_readl(s, 0xB0480100), ==, 0x44434241);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 0);
    g_assert_cmphex(qtest_readl(s, qspi + 0x140) & 0xf00000, ==, 0);
    g_assert_false(qtest_readl(s, rxsrc) & (1U << 24));
    qtest_quit(s);
}

static void test_qspi_dma_duplex(gconstpointer opaque)
{
    bool move_counter = GPOINTER_TO_INT(opaque);
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t qspi = 0xF4401000, dma = 0xF4414000;
    const uint64_t rxch = dma + 0x2000, txch = rxch + 0x20;
    const uint64_t txsrc = 0xF4432000 + 280 * 4;
    uint8_t input[20], output[20];

    for (unsigned i = 0; i < sizeof(input); i++) {
        input[i] = 0xB0 + i;
    }
    qtest_memwrite(s, 0xB0400100, input, sizeof(input));
    qspi_test_clock(s);
    /* Authorize the DMA data master in QSPI APU-P. */
    qtest_writel(s, qspi + 0x44, 1);
    qtest_writel(s, dma, 0);
    dma_test_config(s, dma, 0, sizeof(input), 0x08100088);
    dma_test_config(s, dma, 1, sizeof(input), 0x08200088);
    qtest_writel(s, rxch + 8, qspi + 0x180);
    qtest_writel(s, txch + 0xc, qspi + 0x160);
    qtest_writel(s, dma + 0x1e00, 1U << 16);
    qtest_writel(s, dma + 0x1e04, 1U << 16);
    qtest_writel(s, txsrc, (1U << 23) | (8U << 12) | 1);
    qtest_writel(s, txsrc + 4, (1U << 23) | (8U << 12));
    qtest_writel(s, qspi, 0);
    qtest_writel(s, qspi + 0x114, 0x50000600);
    if (move_counter) {
        qtest_writel(s, qspi + 0x1b4, sizeof(input));
        qtest_writel(s, qspi + 0x1b8, 0x80110000);
    }
    qtest_writel(s, qspi + 0x15c, (!move_counter) | (7U << 23));
    qtest_writel(s, qspi + 0x110, 0x21004000);
    /* Pre-filling BACON in PAUSE records TXF but masks the request.
     * Seed DMA after RUN; old flags are not replayed by EN. */
    qtest_writel(s, qspi + 0x140, 0x200);
    /* Beyond FIFO capacity: all subsequent I/O must be sustained by DMA. */
    for (unsigned i = 0; i < 100; i++) {
        qtest_clock_step(s, 10000);
    }
    qtest_memread(s, 0xB0480100, output, sizeof(output));
    g_assert_cmpmem(output, sizeof(output), input, sizeof(input));
    g_assert_cmphex(qtest_readl(s, rxch + 0x1c) & 0x3fff, ==, 0);
    g_assert_cmphex(qtest_readl(s, txch + 0x1c) & 0x3fff, ==, 0);
    g_assert_cmphex(qtest_readl(s, qspi + 0x140) & 0xff003f, ==, 0);
    /* No CPU ISR disables TX requests at completion: the last refill is late. */
    g_assert_cmphex(qtest_readl(s, dma + 0x1048) & ~0x40000U, ==, 0x20000001);
    g_assert_true(qtest_readl(s, dma + 0x1e04) & 4);
    g_assert_false(qtest_readl(s, 0xF4432930) & (1U << 24)); /* ETRL=0 */
    if (move_counter) {
        g_assert_cmphex(qtest_readl(s, qspi + 0x1b4), ==, sizeof(input));
        g_assert_cmphex(qtest_readl(s, qspi + 0x1b8) & 0x220000, ==, 0x220000);
        g_assert_cmphex(qtest_readl(s, qspi + 0x140) >> 28, ==, 0);
        g_assert_true(qtest_readl(s, txsrc + 16) & (1U << 24));
    }
    qtest_quit(s);
}

static void qspi_test_trigger(QTestState *s, unsigned input)
{
    qtest_set_irq_in(s, "/machine/soc/qspi0", "trigger", input, 0);
    qtest_set_irq_in(s, "/machine/soc/qspi0", "trigger", input, 1);
}

static void test_qspi_hardware_trigger(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4401000, errirq = 0xF4432000 + 282 * 4;

    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    for (unsigned input = 0; input < 2; input++) {
        for (unsigned freeze = 0; freeze < 2; freeze++) {
            qtest_writel(s, base + 0x110, 0x60004000);
            qtest_clock_step(s, 10000);
            qtest_writel(s, base + 0x114, 4 | (input << 14) | (freeze << 13));
            qtest_writel(s, errirq, (1U << 25) | (1U << 28));
            qtest_writel(s, base + 0x15c, (31U << 23) | 1);
            qtest_writel(s, base + 0x160, 0x11223344);
            qtest_writel(s, base + 0x160, 0x55667788);
            qtest_writel(s, base + 0x110, 0x31004000);
            qtest_clock_step(s, 100000);
            g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xff0000, ==, 0x30000);
            qspi_test_trigger(s, 1 - input);
            g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, 0);
            qspi_test_trigger(s, input);
            g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, 4);
            qtest_set_irq_in(s, "/machine/soc/qspi0", "trigger", input, 1);
            g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x1ff, ==, 0);
            qspi_test_trigger(s, input);
            g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x1ff, ==, 4);
            g_assert_true(qtest_readl(s, errirq) & (1U << 24));
            qtest_clock_step_next(s);
            g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x11223344);
            qtest_writel(s, base + 0x150, 4);
            qtest_clock_step(s, 100000);
            g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xf00000, ==, 0);
            qspi_test_trigger(s, input);
            qtest_clock_step_next(s);
            g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==,
                            freeze ? 0x11223344 : 0x55667788);
            g_assert_cmpuint((qtest_readl(s, base + 0x140) >> 16) & 15, ==,
                             freeze ? 2 : 0);
            qspi_test_trigger(s, input);
            if (freeze) {
                qtest_clock_step_next(s);
                g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x11223344);
            } else {
                g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x1ff, ==, 4);
            }
        }
    }
    /* One edge starts an entire long block, not just its first FIFO word. */
    qtest_writel(s, base + 0x110, 0x60004000);
    qtest_clock_step(s, 10000);
    qtest_writel(s, base + 0x114, 0);
    qtest_writel(s, base + 0x15c, (4U << 23) | (1U << 22) | 1);
    qtest_writel(s, base + 0x160, 0xaabbccdd);
    qtest_writel(s, base + 0x160, 0xee);
    qtest_writel(s, base + 0x110, 0x31004000);
    qspi_test_trigger(s, 0);
    for (unsigned i = 0; i < 2; i++) {
        qtest_clock_step_next(s);
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, i ? 0xee : 0xaabbccdd);
    }
    g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, 0);
    /* A clock-disabled edge must not turn into a delayed transfer on restart. */
    qtest_writel(s, base + 0x15c, (7U << 23) | 1);
    qtest_writel(s, base + 0x160, 0x99);
    qtest_writel(s, base, 1);
    qspi_test_trigger(s, 0);
    qtest_writel(s, base, 0);
    /* Disable clears EN; restart in RUN before checking for a stale edge. */
    g_assert_cmphex(qtest_readl(s, base + 0x110) & (1U << 24), ==, 0);
    qtest_writel(s, base + 0x110, 0x31004000);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xf00000, ==, 0);
    qspi_test_trigger(s, 0);
    qtest_clock_step_next(s);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x99);
    qtest_quit(s);
}

static void qspi_egtm_setup(QTestState *s, unsigned qspi, unsigned channel,
                            unsigned select)
{
    uint64_t base = 0xF4401000 + qspi * 0x200;
    uint64_t cluster = 0xF9080000 + (channel / 16) * 0x20000;
    uint64_t tom = cluster + 0x1000 + (channel % 16) * 0x40;
    uint64_t tgc = cluster + 0x1430 + ((channel % 16) / 8) * 0x80;
    uint32_t enable = 2U << (2 * (channel % 8));

    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x120, 0);
    qtest_writel(s, base + 0x114, 1U << 14);
    qtest_writel(s, base + 0x15c, (7U << 23) | 1);
    qtest_writel(s, base + 0x160, 0x55);
    qtest_writel(s, base + 0x160, 0xaa);
    qtest_writel(s, base + 0x110, 0x31004000);
    qtest_writel(s, tom, 1U << 11);
    qtest_writel(s, tom + 0xc, 1000);
    qtest_writel(s, tom + 0x10, 250);
    qtest_writel(s, tom + 0x14, 0);
    qtest_writel(s, 0xF90E1580 + qspi * 4, 0xffffffe0U | select);
    g_assert_cmphex(qtest_readl(s, 0xF90E1580 + qspi * 4), ==, select);
    qtest_writel(s, tgc + 0x40, enable);
    qtest_writel(s, tgc + 0x48, enable);
    qtest_writel(s, tgc, 1);
}

static void test_qspi_egtm_trigger(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    static const unsigned selects[] = { 4, 5, 9, 10, 11, 12 };
    static const unsigned channels[8][6] = {
        { 15, 31, 8, 24, 47, 40 }, { 14, 30, 9, 25, 46, 41 },
        { 13, 29, 10, 26, 45, 42 }, { 12, 28, 11, 27, 44, 43 },
        { 11, 27, 12, 28, 43, 44 }, { 10, 26, 13, 29, 42, 45 },
        { 9, 25, 14, 30, 41, 46 }, { 8, 24, 15, 31, 40, 47 },
    };

    qspi_test_clock(s);
    egtm_setup(s);
    for (unsigned qspi = 0; qspi < 8; qspi++) {
        for (unsigned route = 0; route < ARRAY_SIZE(selects); route++) {
            unsigned n = channels[qspi][route];
            uint64_t base = 0xF4401000 + qspi * 0x200;
            uint64_t tom = 0xF9081000 + (n / 16) * 0x20000 + (n % 16) * 0x40;
            uint64_t tgc = 0xF9081430 + (n / 16) * 0x20000 +
                           ((n % 16) / 8) * 0x80;

            qspi_egtm_setup(s, qspi, n, selects[route]);
            qtest_clock_step(s, 9999);
            g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xf00000, ==, 0);
            qtest_clock_step(s, 1);
            g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, 1);
            g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, 4);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x55);
            /* Stop eGTM while high; restarting it must not create an edge. */
            qtest_writel(s, 0xF90E0000, 1);
            qtest_clock_step(s, 20000);
            qtest_writel(s, 0xF90E0000, 0);
            qtest_clock_step(s, 1500);
            g_assert_cmphex(qtest_readl(s, tom + 0x18), ==, 0);
            g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xf00000, ==, 0);
            qtest_clock_step(s, 8500);
            g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0xaa);
            g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x1ff, ==, 0);
            qtest_writel(s, 0xF90E1580 + qspi * 4, 0);
            qtest_writel(s, tgc + 0x44, 1U << (2 * (n % 8)));
            qtest_writel(s, base + 0x110, 0x60004000);
            qtest_clock_step(s, 10000);
        }
    }
    qtest_quit(s);
}

static void test_qspi_move_counter(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4401000;
    const uint64_t irq = 0xF4432000 + 284 * 4;

    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x110, 0x21004000);
    qtest_writel(s, base + 0x114, 0);
    qtest_writel(s, base + 0x120, 0);
    for (unsigned last = 0; last < 2; last++) {
        for (unsigned count = 1; count <= 3; count++) {
            qtest_writel(s, base + 0x1b8, 0x80550000);
            qtest_writel(s, base + 0x1b4, count);
            qtest_writel(s, base + 0x15c, (7U << 23) | last);
            for (unsigned i = 0; i < count; i++) {
                uint32_t remaining = count - i - 1;
                uint32_t flags = (count > 1 && remaining <= 1 ? 1U << 17 : 0) |
                                 (!remaining ? 1U << 21 : 0);

                qtest_writel(s, irq, (1U << 25) | (1U << 28));
                qtest_writel(s, base + 0x160, 0x40 + i);
                g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==,
                                ((remaining + 1) << 16) | count);
                qtest_clock_step_next(s);
                g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x40 + i);
                g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==,
                                (remaining << 16) | count);
                g_assert_cmphex(qtest_readl(s, base + 0x1b8) & 0x220000, ==, flags);
                g_assert_cmpint(!!(qtest_readl(s, irq) & (1U << 24)), ==,
                                remaining <= 1);
                g_assert_false(qtest_readl(s, irq) & (1U << 27));
                g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==,
                                last || !remaining ? 0 : 6);
                g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x8000, ==, 0);
            }
        }
    }
    /* TRAIL2 applies only to the last counted move: 16 instead of 1 quanta. */
    qtest_writel(s, base + 0x1b8, 0xc0440019);
    qtest_writel(s, base + 0x1b4, 3);
    qtest_writel(s, base + 0x15c, (7U << 23) | 1);
    int64_t duration[3];
    for (unsigned i = 0; i < 3; i++) {
        int64_t start = qtest_clock_step(s, 1);

        qtest_writel(s, base + 0x160, 0x55);
        duration[i] = qtest_clock_step_next(s) - start;
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x55);
    }
    g_assert_cmpint(duration[1], ==, duration[0]);
    g_assert_cmpint(duration[2] - duration[0], ==, 150);
    /* Long continuous prefix is followed by three counted short moves. */
    qtest_writel(s, base + 0x1b8, 0x80550000);
    qtest_writel(s, base + 0x1b4, 3);
    qtest_writel(s, base + 0x15c, (4U << 23) | (1U << 22));
    for (unsigned i = 0; i < 2; i++) {
        qtest_writel(s, base + 0x160, i ? 0x99 : 0x11223344);
        qtest_clock_step_next(s);
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, i ? 0x99 : 0x11223344);
        g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==, 3);
    }
    for (unsigned i = 0; i < 3; i++) {
        unsigned bits = i == 1 ? 16 : 8;

        qtest_writel(s, base + 0x15c, (bits - 1) << 23);
        qtest_writel(s, base + 0x160, i == 1 ? 0xaabb : 0xcc);
        qtest_clock_step_next(s);
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, i == 1 ? 0xaabb : 0xcc);
        g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==, ((2 - i) << 16) | 3);
        g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, i == 2 ? 0 : 6);
    }
    g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x1ff, ==, 0);
    /* CURRENT is read-only; MCOUNT can prepare a later sequence. */
    qtest_writel(s, base + 0x1b8, 0x80440000);
    qtest_writel(s, base + 0x1b4, 0xffff);
    qtest_writel(s, base + 0x15c, (7U << 23) | 1);
    qtest_writel(s, base + 0x160, 0x66);
    g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==, 0xffffffff);
    qtest_writel(s, base + 0x1b4, 0x12340001);
    g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==, 0xffff0001);
    qtest_clock_step_next(s);
    g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==, 0xfffe0001);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==, 0);
    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x110, 0x21004000);
    qtest_writel(s, base + 0x1b8, 1U << 31);
    qtest_writel(s, base + 0x158, (7U << 23) | 1);
    g_assert_true(qtest_readl(s, base + 0x140) & 2);
    g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xf0000, ==, 0);
    qtest_writel(s, base + 0x150, 2);
    qtest_writel(s, base + 0x15c, (7U << 23) | 1);
    qtest_writel(s, base + 0x160, 0x77);
    g_assert_true(qtest_readl(s, base + 0x140) & 2);
    g_assert_cmphex(qtest_readl(s, base + 0x1b4), ==, 0);
    qtest_writel(s, base + 0x1b4, 1);
    qtest_clock_step_next(s);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x77);
    qtest_quit(s);
}

static void test_qspi_move_counter_interrupt(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4401000;
    const uint64_t irq = 0xF4432000 + 284 * 4;

    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x110, 0x21004000);
    qtest_writel(s, base + 0x114, 0);
    for (unsigned kind = 0; kind < 2; kind++) {
        unsigned shift = kind ? 20 : 16;
        uint32_t enabled = 1U << shift;
        uint32_t flag = enabled << 1, clear = enabled << 2, set = enabled << 3;

        qtest_writel(s, base + 0x1b8, 0x00440000);
        qtest_writel(s, irq, (1U << 25) | (1U << 28));
        qtest_writel(s, base + 0x1b8, set);
        g_assert_cmphex(qtest_readl(s, base + 0x1b8), ==, flag);
        g_assert_false(qtest_readl(s, irq) & (1U << 24));
        qtest_writel(s, base + 0x1b8, clear);
        qtest_writel(s, base + 0x1b8, set | enabled);
        g_assert_true(qtest_readl(s, irq) & (1U << 24));
        g_assert_cmphex(qtest_readl(s, base + 0x1b8), ==, flag | enabled);
        g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x8000, ==, 0);
        qtest_writel(s, irq, (1U << 25) | (1U << 28));
        qtest_writel(s, base + 0x1b8, set | enabled);
        g_assert_true(qtest_readl(s, irq) & (1U << 24));
        g_assert_false(qtest_readl(s, irq) & (1U << 27));
        qtest_writel(s, base + 0x1b8, set | enabled);
        g_assert_true(qtest_readl(s, irq) & (1U << 27));
    }
    /* The shared output retains a pending ordinary USR source across MC clear. */
    qtest_writel(s, base + 0x114, 0x8000);
    qtest_writel(s, base + 0x140, 0x8000);
    qtest_writel(s, base + 0x1b8, 0x00440000);
    g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x8000, ==, 0x8000);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base + 0x1b8), ==, 0);
    qtest_quit(s);
}

static void test_qspi_mix_frames(void)
{
    static const unsigned short_bits[] = { 2, 8, 16, 17, 32 };
    static const unsigned long_bytes[] = { 2, 5, 8, 31, 32 };
    QTestState *s = qtest_init("-machine tc4z");

    qspi_test_clock(s);
    for (unsigned controller = 0; controller < 8; controller += 7) {
        uint64_t base = 0xF4401000 + controller * 0x200;

        qtest_writel(s, base, 0);
        qtest_writel(s, base + 0x110, 0x21004000);
        for (unsigned n = 0; n < ARRAY_SIZE(short_bits); n++) {
            unsigned bits = short_bits[n];
            uint32_t mask = bits == 32 ? UINT32_MAX : (1U << bits) - 1;
            uint32_t bacon = ((bits - 1) << 23) | 1;

            qtest_writel(s, base + 0x158, bacon);
            for (unsigned i = 0; i < 3; i++) {
                uint32_t data = (0xaabbcc11 + i) & mask;

                if (i && bits > 16) {
                    qtest_writel(s, base + 0x158, bacon);
                }
                qtest_writel(s, base + 0x158, data);
                qtest_clock_step_next(s);
                g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, data);
            }
        }
        for (unsigned msb = 0; msb < 2; msb++) {
            for (unsigned n = 0; n < ARRAY_SIZE(long_bytes); n++) {
                unsigned remaining = long_bytes[n];
                uint32_t bacon = ((remaining - 1) << 23) | (1U << 22) |
                                 (msb << 21) | 1;

                qtest_writel(s, base + 0x158, bacon);
                while (remaining) {
                    unsigned bytes = msb && (remaining & 3) ? remaining & 3 :
                                      MIN(remaining, 4);
                    uint32_t mask = bytes == 4 ? UINT32_MAX :
                                    (1U << (bytes * 8)) - 1;
                    uint32_t data = 0xabcd1200 | remaining;

                    qtest_writel(s, base + 0x158, data);
                    qtest_clock_step_next(s);
                    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, data & mask);
                    remaining -= bytes;
                }
                g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, 0);
            }
        }
        /* Continuous short frames share one configuration until LAST changes. */
        qtest_writel(s, base + 0x158, 7U << 23);
        for (unsigned i = 0; i < 3; i++) {
            qtest_writeb(s, base + 0x158, 0x41 + i);
            qtest_clock_step_next(s);
            g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x41 + i);
            g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, 6);
        }
        qtest_writel(s, base + 0x158, (7U << 23) | 1);
        qtest_writew(s, base + 0x158, 0x44);
        qtest_clock_step_next(s);
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x44);
        g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x1ff, ==, 0);
    }
    qtest_quit(s);
}

static void test_qspi_mix_fifo(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4401000;
    const uint32_t word_bacon = (31U << 23) | 1;
    const uint32_t long_bacon = (4U << 23) | (1U << 22) | 1;

    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x110, 0x20004000);
    for (unsigned i = 0; i < 3; i++) {
        qtest_writel(s, base + 0x158, word_bacon);
        qtest_writel(s, base + 0x158, 0xaabbcc00 + i);
    }
    qtest_writel(s, base + 0x158, long_bacon);
    qtest_writel(s, base + 0x158, 0x11223344);
    g_assert_cmpuint((qtest_readl(s, base + 0x140) >> 16) & 15, ==, 8);
    qtest_writel(s, base + 0x158, 0x55);
    g_assert_true(qtest_readl(s, base + 0x140) & 8);
    qtest_writel(s, base + 0x110, 0x21004000);
    for (unsigned i = 0; i < 4; i++) {
        qtest_clock_step_next(s);
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==,
                        i < 3 ? 0xaabbcc00 + i : 0x11223344);
    }
    /* The rejected write must not consume the last data slot in MIX parsing. */
    qtest_writel(s, base + 0x158, (7U << 23) | 1);
    qtest_clock_step_next(s);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 1);
    g_assert_false(qtest_readl(s, base + 0x140) & 2);
    qtest_writel(s, base + 0x158, (7U << 23) | 1);
    qtest_writel(s, base + 0x158, 0x42);
    qtest_clock_step_next(s);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x42);
    /* Reset an input stream that still expects the second long-data word. */
    qtest_writel(s, base + 0x158, long_bacon);
    qtest_writel(s, base + 0x158, 0x12345678);
    qtest_writel(s, base + 0x110, 0x60004000);
    qtest_clock_step(s, 10000);
    qtest_writel(s, base + 0x158, word_bacon);
    qtest_writel(s, base + 0x158, 0xdeadbeef);
    qtest_writel(s, base + 0x110, 0x21004000);
    qtest_clock_step_next(s);
    g_assert_cmpuint((qtest_readl(s, base + 0x140) >> 20) & 15, ==, 1);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0xdeadbeef);
    /* XXL is forbidden at this port and does not alter the accepted format. */
    qtest_writel(s, base + 0x158, (1U << 22) | 1);
    g_assert_true(qtest_readl(s, base + 0x140) & 2);
    qtest_writel(s, base + 0x150, 2);
    qtest_writel(s, base + 0x158, word_bacon);
    qtest_writel(s, base + 0x158, 0xcafebabe);
    qtest_clock_step_next(s);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0xcafebabe);
    g_assert_cmphex(qtest_readl(s, base + 0x140) & 0x1ff, ==, 0);
    qtest_quit(s);
}

static void test_qspi_mix_dma(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t qspi = 0xF4401000, dma = 0xF4410000;
    const uint64_t rxch = dma + 0x2000, txch = rxch + 0x20;
    const uint64_t txsrc = 0xF4432000 + 280 * 4;

    for (unsigned frame = 0; frame < 5; frame++) {
        qtest_writel(s, 0xB0400100 + frame * 12, (4U << 23) | (1U << 22) | 1);
        qtest_writel(s, 0xB0400104 + frame * 12, 0x11223300 + frame);
        qtest_writel(s, 0xB0400108 + frame * 12, 0xaa + frame);
    }
    qspi_test_clock(s);
    /* Authorize the DMA data master in QSPI APU-P. */
    qtest_writel(s, qspi + 0x40, 0x10010003);
    qtest_writel(s, dma, 0);
    dma_test_config(s, dma, 0, 10 | (2U << 21), 0x08100088);
    dma_test_config(s, dma, 1, 15 | (2U << 21), 0x08200088);
    qtest_writel(s, rxch + 8, qspi + 0x180);
    qtest_writel(s, txch + 0xc, qspi + 0x158);
    qtest_writel(s, dma + 0x1e00, 1U << 16);
    qtest_writel(s, dma + 0x1e04, 1U << 16);
    qtest_writel(s, txsrc, (1U << 23) | (7U << 12) | 1);
    qtest_writel(s, txsrc + 4, (1U << 23) | (7U << 12));
    qtest_writel(s, qspi, 0);
    qtest_writel(s, qspi + 0x114, 0x50000600);
    qtest_writel(s, qspi + 0x110, 0x21004000);
    /* Seed the empty FIFO; subsequent entries are requested through the IR. */
    qtest_writel(s, txch + 0x1c, 1U << 31);
    for (unsigned i = 0; i < 100; i++) {
        qtest_clock_step(s, 10000);
    }
    for (unsigned frame = 0; frame < 5; frame++) {
        g_assert_cmphex(qtest_readl(s, 0xB0480100 + frame * 8), ==,
                        0x11223300 + frame);
        g_assert_cmphex(qtest_readl(s, 0xB0480104 + frame * 8), ==, 0xaa + frame);
    }
    g_assert_cmphex(qtest_readl(s, rxch + 0x1c) & 0x3fff, ==, 0);
    g_assert_cmphex(qtest_readl(s, txch + 0x1c) & 0x3fff, ==, 0);
    g_assert_cmphex(qtest_readl(s, qspi + 0x140) & 0xff01ff, ==, 0);
    /* Refill after the finite TX transaction records CDTRLER, with ETRL=0. */
    g_assert_cmphex(qtest_readl(s, dma + 0x1048) & ~0x40000U, ==, 0x20000001);
    g_assert_false(qtest_readl(s, 0xF44326e0) & (1U << 24));
    qtest_quit(s);
}

static void test_qspi_long_frames(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4401000;
    const unsigned lengths[] = { 2, 3, 5, 8, 32, 40 };

    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x110, 0x21004000);
    for (unsigned msb = 0; msb < 2; msb++) {
        for (unsigned n = 0; n < ARRAY_SIZE(lengths); n++) {
            unsigned remaining = lengths[n];
            bool xxl = remaining > 32;
            uint32_t bacon = 1 | (1U << 22) | (msb << 21) |
                             (xxl ? 0 : (remaining - 1) << 23);
            qtest_writel(s, base + 0x154, lengths[n] - 1);
            qtest_writel(s, base + 0x15c, bacon);
            while (remaining) {
                unsigned bytes = msb && (remaining & 3) ? remaining & 3 :
                                  MIN(remaining, 4);
                uint32_t mask = bytes == 4 ? UINT32_MAX : (1U << (bytes * 8)) - 1;
                uint32_t data = 0xA1B2C300 | remaining;
                qtest_writel(s, base + 0x160, data);
                qtest_clock_step_next(s);
                remaining -= bytes;
                g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, data & mask);
                /* CS stays active in EXPECT between words of the same block. */
                g_assert_cmphex(qtest_readl(s, base + 0x140) >> 28, ==,
                                remaining ? 6 : 0);
                if (xxl) {
                    g_assert_cmphex(qtest_readl(s, base + 0x154) >> 16, ==,
                                    remaining ? remaining - 1 : 0);
                }
            }
            qtest_writel(s, base + 0x160, 0xDEADBEEF); /* Long-frame padding. */
            qtest_clock_step(s, 10000);
            g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xff01ff, ==, 0);
        }
    }
    /* A configuration entry in the middle of a long block is ignored. */
    qtest_writel(s, base + 0x15c, 1 | (1U << 22) | (4U << 23));
    qtest_writel(s, base + 0x160, 0x12345678);
    qtest_writel(s, base + 0x15c, 1 | (15U << 23));
    qtest_writel(s, base + 0x160, 0xAABBCCDD);
    qtest_clock_step_next(s);
    qtest_clock_step_next(s);
    g_assert_true(qtest_readl(s, base + 0x140) & 2);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0x12345678);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 0xDD);
    qtest_writel(s, base + 0x150, 2);
    /* DL=0 in bit mode encodes two bits. */
    qtest_writel(s, base + 0x15c, 1);
    qtest_writel(s, base + 0x160, UINT32_MAX);
    qtest_clock_step_next(s);
    g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, 3);
    qtest_quit(s);
}

/* Byte stream on the external wire, packed in MSB-first FIFO entries. */
static void qspi_flash_frame(QTestState *s, unsigned cs, const uint8_t *tx,
                             uint8_t *rx, unsigned length)
{
    const uint64_t base = 0xF4401000;
    uint32_t bacon = (cs << 28) | (1U << 21) | 1;
    unsigned remaining = length, pos = 0;

    if (length == 1) {
        bacon |= 7U << 23;
    } else {
        bacon |= 1U << 22;
        if (length <= 32) {
            bacon |= (length - 1) << 23;
        } else {
            qtest_writel(s, base + 0x154, length - 1);
        }
    }
    qtest_writel(s, base + 0x15c, bacon);
    while (remaining) {
        unsigned bytes = remaining & 3 ? remaining & 3 : MIN(remaining, 4);
        uint32_t word = 0, received;

        for (unsigned i = 0; i < bytes; i++) {
            word = (word << 8) | tx[pos + i];
        }
        qtest_writel(s, base + 0x160, word);
        qtest_clock_step_next(s);
        received = qspi_bus_read(s, base + 0x180, 4);
        for (unsigned i = 0; i < bytes; i++) {
            rx[pos + i] = received >> (8 * (bytes - i - 1));
        }
        pos += bytes;
        remaining -= bytes;
    }
    g_assert_cmphex(qtest_readl(s, base + 0x140) & 0xf0ff01ff, ==, 0);
}

static void test_qspi_external_flash(void)
{
    QTestState *s = qtest_init("-machine tc4z "
                             "-device w25q32,bus=qspi0,cs=0 "
                             "-device w25q32,bus=qspi0,cs=3");
    const uint64_t base = 0xF4401000;
    uint8_t tx[44] = { 0x9f }, rx[44];
    const uint8_t id[] = { 0xef, 0x40, 0x16 };

    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x148, 0xffff0000);
    qtest_writel(s, base + 0x110, 0x21000000);
    qspi_flash_frame(s, 0, tx, rx, 4);
    g_assert_cmpmem(rx + 1, 3, id, sizeof(id));
    qspi_flash_frame(s, 3, tx, rx, 4);
    g_assert_cmpmem(rx + 1, 3, id, sizeof(id));
    qspi_flash_frame(s, 1, tx, rx, 4);
    g_assert_cmphex(rx[1] | rx[2] | rx[3], ==, 0);

    /* ECON byte permutations on both sides of the real serial exchange. */
    for (unsigned be = 0; be < 4; be++) {
        const uint32_t request[] = { 0x9f000000, 0x009f0000,
                                     0x0000009f, 0x9f000000 };
        const uint32_t response[] = { 0x00ef4016, 0xef001640,
                                      0x1640ef00, 0x00ef4016 };
        qtest_writel(s, base + 0x120, 0x1450 | (be << 30));
        qtest_writel(s, base + 0x15c, 1 | (1U << 21) | (31U << 23));
        qtest_writel(s, base + 0x160, request[be]);
        qtest_clock_step_next(s);
        g_assert_cmphex(qspi_bus_read(s, base + 0x180, 4), ==, response[be]);
    }
    qtest_writel(s, base + 0x120, 0x1450);

    /* Program beyond FIFO capacity, then read from each independent CS. */
    for (unsigned cs = 0; cs <= 3; cs += 3) {
        unsigned length = cs ? 41 : 44;
        uint8_t expected[40];

        tx[0] = 0x06; /* WREN must be ended by a CS edge. */
        qspi_flash_frame(s, cs, tx, rx, 1);
        tx[0] = 0x02;
        tx[1] = 0;
        tx[2] = 1;
        tx[3] = 0x20;
        for (unsigned i = 4; i < length; i++) {
            tx[i] = expected[i - 4] = 0xa5 ^ (i * 13 + cs);
        }
        qspi_flash_frame(s, cs, tx, rx, length);
        tx[0] = 0x03;
        memset(tx + 4, 0, length - 4);
        qspi_flash_frame(s, cs, tx, rx, length);
        g_assert_cmpmem(rx + 4, length - 4, expected, length - 4);
        if (!cs) {
            qspi_flash_frame(s, 3, tx, rx, length);
            for (unsigned i = 4; i < length; i++) {
                g_assert_cmphex(rx[i], ==, 0xff);
            }
        }
    }
    /* A machine reset reconnects neither pin and starts a fresh transaction. */
    qtest_system_reset(s);
    qspi_test_clock(s);
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x148, 0xffff0000);
    qtest_writel(s, base + 0x110, 0x21000000);
    memset(tx, 0, 4);
    tx[0] = 0x9f;
    qspi_flash_frame(s, 0, tx, rx, 4);
    g_assert_cmpmem(rx + 1, 3, id, sizeof(id));
    qtest_quit(s);
}

static void tc4z_wait_migration(QTestState *s)
{
    gint64 deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;

    for (;;) {
        QDict *reply = qtest_qmp(s, "{ 'execute': 'query-migrate' }");
        QDict *result = qdict_get_qdict(reply, "return");
        const char *status = qdict_get_str(result, "status");
        bool complete = !strcmp(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        g_assert_cmpstr(status, !=, "cancelled");
        qobject_unref(reply);
        if (complete) {
            break;
        }
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
}

static void cpu_prot_set_state(QTestState *s, uint64_t address, unsigned state)
{
    if (state == 1) {
        qtest_writel(s, address, 12);
    } else if (state == 2 || state == 3) {
        qtest_writel(s, address, 13);
        if (state == 3) {
            qtest_writel(s, address, 10);
        }
    }
    if (state) {
        qtest_writel(s, address, 8 | state);
    }
    g_assert_cmphex(qtest_readl(s, address), ==, state);
}

static void test_cpu_prot_states(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t offsets[] = { 0xe080, 0xe088, 0xe0c0 };
    /* Table 28: transitions initiated by a non-secure PROT owner. */
    const uint8_t transitions[] = { 0xf0, 0x10, 0x08, 0, 0xc2, 0xc4, 0, 0 };

    for (unsigned old = 0; old < 8; old++) {
        qtest_system_reset(s);
        for (unsigned next = 0; next < 8; next++) {
            uint64_t prot = CPU_BASE(next % 6) + offsets[next / 6];
            bool valid = transitions[old] & (1 << next);

            cpu_prot_set_state(s, prot, old);
            /* Owner and state form one transaction: no partial owner update
             * when the state transition is invalid. */
            qtest_writel(s, prot, 0xc2000008 | next);
            g_assert_cmphex(qtest_readl(s, prot), ==,
                            valid ? 0x42000000 | next : old);
        }
    }
    qtest_system_reset(s);
    for (unsigned core = 0; core < 6; core++) {
        for (unsigned n = 0; n < 3; n++) {
            uint64_t prot = CPU_BASE(core) + offsets[n];

            qtest_writeb(s, prot, 12);
            qtest_writew(s, prot, 12);
            g_assert_cmphex(qtest_readl(s, prot), ==, 0);
            qtest_writel(s, prot, 0x0000fff0); /* no write enables */
            g_assert_cmphex(qtest_readl(s, prot), ==, 0);
            qtest_writel(s, prot, 0xffffffff);
            g_assert_cmphex(qtest_readl(s, prot), ==, 0x7fff0007);
            /* An unspecified qtest initiator must not impersonate TAG63. */
            qtest_writel(s, prot, 0x80000000);
            g_assert_cmphex(qtest_readl(s, prot), ==, 0x7fff0007);
        }
    }
    qtest_quit(s);
}

static void test_cpu_prot_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t base = CPU_BASE(3);
    const uint32_t offsets[] = { 0xe080, 0xe088, 0xe0c0 };

    g_assert_cmphex(qtest_readl(s, base + 0x19400), ==, UINT32_MAX);
    qtest_writel(s, base + 0x19400, 0);
    g_assert_cmphex(qtest_readl(s, base + 0x19400), ==, 0xfffffcc7);
    qtest_writel(s, base + 0x1fe28, 0xd0009000);
    for (unsigned n = 0; n < 3; n++) {
        cpu_prot_set_state(s, base + offsets[n], n == 2 ? 1 : 4);
    }
    qtest_writel(s, base + 0x1fe28, 0xd000a000);
    g_assert_cmphex(qtest_readl(s, base + 0x1fe28), ==, 0xd0009000);
    qtest_writel(s, base + 0, 1); /* CLC protected by SFRE */
    g_assert_cmphex(qtest_readl(s, base), ==, 0);
    qtest_writeq(s, base + 0x20, 0x12345678); /* ABS protected by SFRSE */
    g_assert_cmphex(qtest_readl(s, base + 0x20), ==, 0);
    qtest_writel(s, base + 0xd000, 1);
    qtest_writel(s, base + 0xd004, 1);
    wait_kernel_reset(s, 3, 4);
    for (unsigned n = 0; n < 3; n++) {
        g_assert_cmphex(qtest_readl(s, base + offsets[n]), ==, n == 2 ? 1 : 4);
    }
    g_assert_cmphex(qtest_readl(s, base + 0x19400), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, base + 0x1fe28), ==, 0);
    qtest_writel(s, base + 0x1fe28, 0xd000a000);
    g_assert_cmphex(qtest_readl(s, base + 0x1fe28), ==, 0);
    qtest_writel(s, base + 0xe0c0, 12);
    /* The detailed register table also gates KRSTCLR with PROTRSTE. */
    qtest_writel(s, base + 0xd008, 1);
    g_assert_cmphex(qtest_readl(s, base + 0xd000), ==, 4);
    qtest_writel(s, base + 0xd000, 1);
    qtest_writel(s, base + 0xd004, 1);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, base + 0xd000), ==, 4);
    /* Hardware kernel reset is independent of the software PROTRSTE gate. */
    qtest_set_irq_in(s, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 1);
    wait_kernel_reset(s, 3, 6);
    g_assert_cmphex(qtest_readl(s, base + 0xe0c0), ==, 4);

    qtest_system_reset(s);
    for (unsigned core = 0; core < 6; core++) {
        for (unsigned n = 0; n < 3; n++) {
            uint64_t prot = CPU_BASE(core) + offsets[n];

            g_assert_cmphex(qtest_readl(s, prot), ==, 0);
            cpu_prot_set_state(s, prot, n);
        }
    }
    qtest_writel(s, 0xf0060154, 0x10000);
    for (unsigned core = 0; core < 6; core++) {
        for (unsigned n = 0; n < 3; n++) {
            g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + offsets[n]), ==,
                            n ? n : 6);
        }
    }
    qtest_system_reset(s);
    for (unsigned core = 0; core < 6; core++) {
        for (unsigned n = 0; n < 3; n++) {
            g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + offsets[n]), ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_cpu_prot_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-prot-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core);

        qtest_writel(from, base + 0x18100, 0xffffffff);
        qtest_writel(from, base + 0x18104, 0xffffffff);
        qtest_writel(from, base + 0x1900c, 0xffffffff);
        qtest_writel(from, base + 0x19400, 0);
        qtest_writel(from, base + 0x1fe28, 0xd0009000 + 16 * core);
        cpu_prot_set_state(from, base + 0xe080, core);
        cpu_prot_set_state(from, base + 0xe088, 4);
        qtest_writel(from, base + 0xe088, 0xc0000000 | core << 25);
    }
    qtest_writel(from, 0xf0060154, 0x10000);
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core);

        g_assert_cmphex(qtest_readl(to, base + 0xe080), ==, core ? core : 6);
        g_assert_cmphex(qtest_readl(to, base + 0xe088), ==, 0x40000004 | core << 25);
        g_assert_cmphex(qtest_readl(to, base + 0xe0c0), ==, 6);
        g_assert_cmphex(qtest_readl(to, base + 0x18100), ==, 0x1bff);
        g_assert_cmphex(qtest_readl(to, base + 0x18104), ==, 0x2bff);
        g_assert_cmphex(qtest_readl(to, base + 0x1900c), ==, 1 << 24);
        g_assert_cmphex(qtest_readl(to, base + 0x19400), ==, 0xfffffcc7);
        qtest_writel(to, base + 0x19400, UINT32_MAX);
        g_assert_cmphex(qtest_readl(to, base + 0x19400), ==, 0xfffffcc7);
        qtest_writel(to, base + 0x1fe28, 0xd000a000);
        g_assert_cmphex(qtest_readl(to, base + 0x1fe28), ==,
                        core == 1 || core == 2 ? 0xd000a000 : 0xd0009000 + 16 * core);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_cpu_apu_states(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t reset[] = {
        0x10000003, 0, UINT32_MAX, UINT32_MAX, 0x00ff00ff, 0x00ff00ff,
    };
    const uint32_t staged[] = {
        0x10000002, 0x80000001, 0x10000004, 0x80000002, 0x005500aa, 0x00810042,
    };

    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core);

        for (unsigned r = 0; r < 6; r++) {
            g_assert_cmphex(qtest_readl(s, base + 0xe0a0 + r * 4), ==, reset[r]);
            g_assert_cmphex(qtest_readl(s, base + 0xe600 + r * 4), ==, reset[r]);
            qtest_writel(s, base + 0xe600 + r * 4, ~reset[r]);
            g_assert_cmphex(qtest_readl(s, base + 0xe600 + r * 4), ==, reset[r]);
        }
        cpu_prot_set_state(s, base + 0xe088, 1);
        for (unsigned r = 0; r < 6; r++) {
            qtest_writel(s, base + 0xe0a0 + r * 4, staged[r]);
            g_assert_cmphex(qtest_readl(s, base + 0xe0a0 + r * 4), ==, staged[r]);
            g_assert_cmphex(qtest_readl(s, base + 0xe600 + r * 4), ==, reset[r]);
        }
        qtest_writel(s, base + 0xe088, 12);
        for (unsigned r = 0; r < 6; r++) {
            qtest_writel(s, base + 0xe0a0 + r * 4, reset[r]);
            g_assert_cmphex(qtest_readl(s, base + 0xe0a0 + r * 4), ==, staged[r]);
            g_assert_cmphex(qtest_readl(s, base + 0xe600 + r * 4), ==, staged[r]);
        }
        /* Debug/qtest has TAG28 and no valid VM/PRS. Revoking that TAG also
         * denies physical writes; it never gives all masters implicit access. */
        qtest_writel(s, base + 0x1fe28, 0xd000a000);
        g_assert_cmphex(qtest_readl(s, base + 0x1fe28), ==, 0xd000a000);
        qtest_writel(s, base + 0xe088, 9);
        qtest_writel(s, base + 0xe0a0, 0);
        qtest_writel(s, base + 0xe088, 12);
        qtest_writel(s, base + 0x1fe28, 0xd000b000);
        g_assert_cmphex(qtest_readl(s, base + 0x1fe28), ==, 0xd000a000);
    }
    qtest_quit(s);
}

static void test_cpu_apu_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    uint64_t base = CPU_BASE(3);

    qtest_writel(s, base + 0xe0a0, 0x10000080);
    cpu_prot_set_state(s, base + 0xe088, 1);
    qtest_writel(s, base + 0xe0a0, 0x10000040);
    qtest_writel(s, base + 0xd000, 1);
    qtest_writel(s, base + 0xd004, 1);
    wait_kernel_reset(s, 3, 4);
    g_assert_cmphex(qtest_readl(s, base + 0xe088), ==, 1);
    g_assert_cmphex(qtest_readl(s, base + 0xe0a0), ==, 0x10000040);
    g_assert_cmphex(qtest_readl(s, base + 0xe600), ==, 0x10000080);
    qtest_writel(s, base + 0xe088, 12);
    g_assert_cmphex(qtest_readl(s, base + 0xe600), ==, 0x10000040);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, base + 0xe088), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0xe0a0), ==, 0x10000003);
    g_assert_cmphex(qtest_readl(s, base + 0xe600), ==, 0x10000003);
    qtest_quit(s);
}

static void test_cpu_apu_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-apu-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core);

        for (unsigned r = 0; r < 6; r++) {
            qtest_writel(from, base + 0xe0a0 + r * 4, (r + 1) << core);
        }
        cpu_prot_set_state(from, base + 0xe088, 1);
        for (unsigned r = 0; r < 6; r++) {
            qtest_writel(from, base + 0xe0a0 + r * 4, (r + 1) << (core + 16));
        }
    }
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core);

        g_assert_cmphex(qtest_readl(to, base + 0xe088), ==, 1);
        for (unsigned r = 0; r < 6; r++) {
            g_assert_cmphex(qtest_readl(to, base + 0xe600 + r * 4), ==, (r + 1) << core);
            g_assert_cmphex(qtest_readl(to, base + 0xe0a0 + r * 4), ==, (r + 1) << (core + 16));
        }
        qtest_writel(to, base + 0xe088, 12);
        for (unsigned r = 0; r < 6; r++) {
            g_assert_cmphex(qtest_readl(to, base + 0xe600 + r * 4), ==, (r + 1) << (core + 16));
        }
    }
    qtest_quit(from);
    qtest_quit(to);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_dma_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, base, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x28), ==, 0x4c000000);
        qtest_writel(s, base + 0x28, 0x80000f00);
        g_assert_cmphex(qtest_readl(s, base + 0x28), ==, 0x4c000000);
        /* qtest has TAG28, not CPU0 or CPUcs. Invalid transitions are atomic. */
        qtest_writel(s, base + 0x24, 0xc0000009);
        g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0);
        qtest_writel(s, base + 0x24, 0xdc000000);
        for (unsigned p = 0; p < (unit ? 8 : 16); p++) {
            uint64_t rp = base + 0x1000 + p * 0x80;

            qtest_writel(s, rp + 0x30, 0x80000001 | ((p & 7) << 24));
            g_assert_cmphex(qtest_readl(s, rp + 0x30), ==,
                            0x80000001 | ((p & 7) << 24));
            qtest_writel(s, rp + 0x30, 0x80000003);
            g_assert_cmphex(qtest_readl(s, rp + 0x30), ==,
                            0x80000001 | ((p & 7) << 24));
            qtest_writel(s, rp, 0x10000000 | p);
            qtest_writel(s, rp + 0x20, 0xdc00000c);
            qtest_writel(s, rp, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, rp), ==, 0x10000000 | p);
            qtest_writel(s, rp + 0x20, 9);
            qtest_writel(s, rp, 0x10010000 | p);
            g_assert_cmphex(qtest_readl(s, rp), ==, 0x10010000 | p);
        }
        qtest_writel(s, base + 0x24, 12);
        qtest_writel(s, base + 0x1030, 0);
        qtest_writel(s, base, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x1030), ==, 0x80000001);
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
        qtest_writel(s, base + 0x24, 9);
        qtest_writel(s, base + 0x1030, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x1030), ==, 1);
    }
    qtest_quit(s);
}

static void test_dma_protection_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, base, 0);
        qtest_writel(s, base + 0x11b0, 0x87ff0001);
        qtest_writel(s, base + 0x1180, UINT32_MAX);
        qtest_writel(s, base + 0x11a0, 0xdc00000e);
        qtest_writel(s, base + 0x24, 0xdc00000e);
    }
    qtest_system_reset(s);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        g_assert_cmphex(qtest_readl(s, base + 0x24), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x28), ==, 0x4c000000);
        g_assert_cmphex(qtest_readl(s, base + 0x11a0), ==, 0);
        qtest_writel(s, base, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x11b0), ==, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x1180), ==, 0x10000003);
    }
    qtest_quit(s);
}

static void test_dma_protection_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-dma-prot-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        qtest_writel(from, base, 0);
        qtest_writel(from, base + 0x11b0, 0x87ff0001);
        qtest_writel(from, base + 0x1180, 0x10000001);
        qtest_writel(from, base + 0x11b8, 0x12345678);
        qtest_writel(from, base + 0x11a0, 0xdc00000c);
        qtest_writel(from, base + 0x24, 0xdc00000c);
    }
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        g_assert_cmphex(qtest_readl(to, base + 0x24), ==, 0x5c000004);
        g_assert_cmphex(qtest_readl(to, base + 0x28), ==, 0x4c000000);
        g_assert_cmphex(qtest_readl(to, base + 0x11a0), ==, 0x5c000004);
        qtest_writel(to, base + 0x11b0, 1);
        qtest_writel(to, base + 0x1180, 0);
        g_assert_cmphex(qtest_readl(to, base + 0x11b0), ==, 0x87ff0001);
        g_assert_cmphex(qtest_readl(to, base + 0x1180), ==, 0x10000001);
        g_assert_cmphex(qtest_readl(to, base + 0x11b8), ==, 0x12345678);
        /* Run locks configuration, not data registers granted by the APU. */
        qtest_writel(to, base + 0x11b8, 0x34567890);
        g_assert_cmphex(qtest_readl(to, base + 0x11b8), ==, 0x34567890);
        qtest_writel(to, base + 0x24, 9);
        qtest_writel(to, base + 0x11a0, 9);
        qtest_writel(to, base + 0x11b0, 1);
        qtest_writel(to, base + 0x1180, 0);
        g_assert_cmphex(qtest_readl(to, base + 0x11b0), ==, 1);
        g_assert_cmphex(qtest_readl(to, base + 0x1180), ==, 0);
        qtest_writel(to, base + 0x11b8, 0x56789012);
        g_assert_cmphex(qtest_readl(to, base + 0x11b8), ==, 0x34567890);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_unlink(path);
    g_rmdir(directory);
}

/* Use RP3/channel5, not RP0, to check both HRR selection and MODE.TAGOFF. */
static uint32_t apu_dma_move(QTestState *s, unsigned unit, uint32_t mode,
                             uint32_t source, uint32_t dest)
{
    uint64_t base = 0xf4410000 + unit * 0x4000;
    uint64_t ch = base + 0x2000 + 5 * 0x20, rp = base + 0x1180;
    uint32_t error;
    uint32_t lmu_dest = dest & ~0x20000000u;

    /* These tests protect the peripheral endpoint. Its mover must separately
     * own the LMU scratch destination used to observe a successful read. */
    if (lmu_dest >= 0x90400000 && lmu_dest < 0x90700000) {
        unsigned bank = (lmu_dest - 0x90400000) / 0x80000;
        unsigned tag = (unit ? 32 : 16) + ((mode >> 24) & 7);
        uint64_t cfg = 0xfb000000ULL + bank * 0x10000;
        uint64_t wr = cfg + 0x300 + (tag / 32) * 4;

        qtest_writel(s, cfg + 0x70, 0);
        qtest_writel(s, wr, qtest_readl(s, wr) | (1u << (tag & 31)));
    }
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x1800 + 5 * 4, 0);
    qtest_writel(s, rp + 0x30, 0x80000000 | mode);
    qtest_writel(s, base + 0x1800 + 5 * 4, 0x13);
    qtest_writel(s, ch + 0x10, 0x08000088);
    qtest_writel(s, ch + 0x14, 1 | (2U << 21));
    qtest_writel(s, rp + 0x4c, UINT32_MAX);
    qtest_writel(s, ch + 8, source);
    qtest_writel(s, ch + 0xc, dest);
    qtest_writel(s, ch + 0x1c, (1U << 26) | (1U << 31));
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, ch + 0x1c) & 0x3fff, ==, 0);
    error = qtest_readl(s, rp + 0x48);
    if (error & 0xffff0000) {
        g_assert_cmphex(error & 0x7f, ==, 5);
    }
    return error & 0xffff0000;
}

static void test_i2c_dma_apu(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t ram = 0xb0408000;

    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned i2c = 0; i2c < 3; i2c++) {
            uint32_t b = I2C_BASE(i2c), w = b + 0x10000;

            for (unsigned read = 0; read < 2; read++) {
                for (unsigned tagoff = 0; tagoff < 8; tagoff++) {
                    unsigned tag = (unit ? 32 : 16) + tagoff;

                    for (unsigned allow = 0; allow < 2; allow++) {
                        uint32_t masks[2] = { 1U << 28, 0 };
                        uint32_t error;

                        masks[tag / 32] |= allow ? 1U << (tag & 31) : 0;
                        qtest_writel(s, w + (read ? 0x48 : 0x40), masks[0]);
                        qtest_writel(s, w + (read ? 0x4c : 0x44), masks[1]);
                        qtest_writel(s, b + 0x84, 0);
                        qtest_writel(s, ram, read ? 0xa5a5a5a5 : 5);
                        error = apu_dma_move(s, unit, 1 | (tagoff << 24),
                            read ? w + 8 : ram, read ? ram : b + 0x84);
                        g_assert_cmphex(error, ==, allow ? 0 : 1U << (read ? 16 : 17));
                        g_assert_cmphex(qtest_readl(s, read ? ram : b + 0x84), ==,
                            allow ? (read ? 0x00c2c000 : 5) : read ? 0xa5a5a5a5 : 0);
                    }
                }
            }
            qtest_writel(s, w + 0x40, UINT32_MAX);
            qtest_writel(s, w + 0x44, 0xff);
            qtest_writel(s, w + 0x48, UINT32_MAX);
            qtest_writel(s, w + 0x4c, 0xff);
            for (unsigned prs = 0; prs < 2; prs++) {
                for (unsigned read = 0; read < 2; read++) {
                    for (unsigned id = 0; id < 8; id++) {
                        for (unsigned valid = 0; valid < 2; valid++) {
                            uint32_t pid = prs ? id << 4 : id;
                            uint32_t field = w + (prs ? 0x54 : 0x50);
                            uint32_t error;

                            pid |= valid ? (prs ? 0x80 : 8) : 0;
                            qtest_writel(s, field, 0x00ff00ff & ~(1U << (id + (read ? 0 : 16))));
                            qtest_writel(s, b + 0x84, read ? 5 : 0);
                            qtest_writel(s, ram, read ? 0xa5a5a5a5 : 5);
                            error = apu_dma_move(s, unit, 1 | (pid << 16),
                                read ? w + 8 : ram, read ? ram : b + 0x84);
                            g_assert_cmphex(error, ==, valid ? 1U << (read ? 16 : 17) : 0);
                            g_assert_cmphex(qtest_readl(s, read ? ram : b + 0x84), ==,
                                !valid ? (read ? 0x00c2c000 : 5) : read ? 0xa5a5a5a5 : 0);
                            if (read) {
                                /* The kernel's U read bypasses the same denied
                                 * VM/PRS which blocks the wrapper ID read. */
                                g_assert_cmphex(apu_dma_move(s, unit, 1 | (pid << 16),
                                                            b + 0x84, ram), ==, 0);
                                g_assert_cmphex(qtest_readl(s, ram), ==, 5);
                            }
                            qtest_writel(s, field, 0x00ff00ff);
                        }
                    }
                }
            }
            qtest_writel(s, w + 0x48, 0);
            qtest_writel(s, w + 0x4c, 0);
            qtest_writel(s, b + 0x84, 5);
            g_assert_cmphex(apu_dma_move(s, unit, 0, b + 0x84, ram), ==, 0);
            g_assert_cmphex(qtest_readl(s, ram), ==, 5);
            g_assert_cmphex(apu_dma_move(s, unit, 1, w + 0x60, ram), ==, 0);
            g_assert_cmphex(qtest_readl(s, ram), ==, 0);
            g_assert_cmphex(apu_dma_move(s, unit, 0, w + 0x60, ram), ==, 1U << 16);
            qtest_writel(s, w + 0x48, UINT32_MAX);
            qtest_writel(s, w + 0x4c, 0xff);
            qtest_writel(s, ram, 3);
            g_assert_cmphex(apu_dma_move(s, unit, 0, ram, b + 0x84), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x84), ==, 3);
            g_assert_cmphex(apu_dma_move(s, unit, 0, ram, w + 0x60), ==, 1U << 17);
            g_assert_cmphex(qtest_readl(s, w + 0x60), ==, 0);
            qtest_writel(s, w + 0x40, 1U << 28);
            qtest_writel(s, w + 0x44, 0);
            g_assert_cmphex(apu_dma_move(s, unit, 1, ram, b + 0x8000), ==, 1U << 17);
            g_assert_cmphex(qtest_readl(s, b + 0x64), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x38), ==, 0);
            qtest_writel(s, w + 0x40, UINT32_MAX);
            qtest_writel(s, w + 0x44, 0xff);
            /* Now authorized, the same invalid FIFO operation reports its
             * peripheral error rather than an APU bus error. */
            g_assert_cmphex(apu_dma_move(s, unit, 1, ram, b + 0x8000), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x64), ==, 8);
            qtest_writel(s, b + 0x68, 8);
        }
    }
    qtest_quit(s);
}

static void test_i2c_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    static const uint32_t reset[] = {
        0x10000003, 0, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
    };

    for (unsigned unit = 0; unit < 3; unit++) {
        uint64_t b = I2C_BASE(unit) + 0x10000;

        for (unsigned i = 0; i < ARRAY_SIZE(reset); i++) {
            g_assert_cmphex(qtest_readl(s, b + 0x40 + i * 4), ==, reset[i]);
        }
        g_assert_cmphex(qtest_readl(s, b + 8), ==, 0x00c2c000);
        i2c_test_init(s, b - 0x10000);
        qtest_writel(s, b + 0x20, 0xdc00000c); /* Cerberus owner, Run. */
        qtest_writel(s, b, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 0);
        qtest_writeb(s, b + 0x20, 9); /* Run -> Config, owner retained. */
        qtest_writeb(s, b + 0x23, 0xdc);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0x5c000001);
        qtest_writel(s, b + 0x24, 0xc);
        qtest_writel(s, b + 0x40, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x40), ==, reset[0]);
        qtest_writew(s, b + 0x24, 9);
        qtest_writel(s, b + 0x40, 0x10010003);
        qtest_writel(s, b + 0x44, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, b + 0x44), ==, 0xff);
        qtest_writel(s, b - 0x10000 + 0x84, 0x15);
        qtest_writel(s, b + 0x60, 3);
        qtest_writel(s, b + 0xc, 1);
        qtest_writel(s, b + 0x10, 1);
        qtest_clock_step(s, 40);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b - 0x10000 + 0x84), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0x5c000001);
        g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0x10010003);
        g_assert_cmphex(qtest_readl(s, b + 0x44), ==, 0xff);
        g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 3);
        qtest_system_reset(s);
        for (unsigned i = 0; i < ARRAY_SIZE(reset); i++) {
            g_assert_cmphex(qtest_readl(s, b + 0x40 + i * 4), ==, reset[i]);
        }
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    }
    qtest_quit(s);
}

static void test_qspi_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    static const uint32_t reset[] = {
        0x10000003, 0, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
    };

    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000ULL + unit * 0x200;

        for (unsigned i = 0; i < ARRAY_SIZE(reset); i++) {
            g_assert_cmphex(qtest_readl(s, b + 0x40 + i * 4), ==, reset[i]);
        }
        g_assert_cmphex(qtest_readl(s, b + 8), ==, 0x00c0c006);
        qtest_writel(s, b, 0);
        qtest_writel(s, b + 0x20, 0xdc00000c); /* Cerberus owner, Run. */
        qtest_writel(s, b, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 0);
        qtest_writeb(s, b + 0x20, 9); /* Run -> Config, owner retained. */
        qtest_writeb(s, b + 0x23, 0xdc);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0x5c000001);
        qtest_writel(s, b + 0x24, 0xc);
        qtest_writel(s, b + 0x40, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x40), ==, reset[0]);
        qtest_writew(s, b + 0x24, 9);
        qtest_writel(s, b + 0x40, 0x10010003);
        qtest_writel(s, b + 0x44, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, b + 0x44), ==, 0xff);
        qtest_writel(s, b + 0x104, 0x1234);
        qtest_writel(s, b + 0xc, 1);
        qtest_writel(s, b + 0x10, 1);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x104), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0x5c000001);
        g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0x10010003);
        g_assert_cmphex(qtest_readl(s, b + 0x44), ==, 0xff);
        qtest_system_reset(s);
        for (unsigned i = 0; i < ARRAY_SIZE(reset); i++) {
            g_assert_cmphex(qtest_readl(s, b + 0x40 + i * 4), ==, reset[i]);
        }
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    }
    qtest_quit(s);
}

static void test_qspi_dma_apu(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t ram = 0xb0408000;

    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned qspi = 0; qspi <= 7; qspi += 7) {
            uint32_t b = 0xf4401000 + qspi * 0x200;

            for (unsigned read = 0; read < 2; read++) {
                for (unsigned tagoff = 0; tagoff < 8; tagoff++) {
                    unsigned tag = (unit ? 32 : 16) + tagoff;

                    for (unsigned allow = 0; allow < 2; allow++) {
                        uint32_t masks[2] = { 1U << 28, 0 };
                        uint32_t error;

                        masks[tag / 32] |= allow ? 1U << (tag & 31) : 0;
                        qtest_writel(s, b + (read ? 0x48 : 0x40), masks[0]);
                        qtest_writel(s, b + (read ? 0x4c : 0x44), masks[1]);
                        qtest_writel(s, b + 0x104, read ? 0x1234 : 0);
                        qtest_writel(s, ram, read ? 0xa5a5a5a5 : 0x1234);
                        error = apu_dma_move(s, unit, 1 | (tagoff << 24),
                            read ? b + 0x104 : ram, read ? ram : b + 0x104);
                        g_assert_cmphex(error, ==, allow ? 0 : 1U << (read ? 16 : 17));
                        g_assert_cmphex(qtest_readl(s, read ? ram : b + 0x104), ==,
                            allow ? 0x1234 : read ? 0xa5a5a5a5 : 0);
                    }
                }
            }
            /* VM/PRS validity must be considered independently of TAG. */
            qtest_writel(s, b + 0x40, UINT32_MAX);
            qtest_writel(s, b + 0x44, 0xff);
            qtest_writel(s, b + 0x48, UINT32_MAX);
            qtest_writel(s, b + 0x4c, 0xff);
            for (unsigned prs = 0; prs < 2; prs++) {
                for (unsigned read = 0; read < 2; read++) {
                    for (unsigned id = 0; id < 8; id++) {
                        for (unsigned valid = 0; valid < 2; valid++) {
                            uint32_t pid = prs ? id << 4 : id;
                            uint32_t field = b + (prs ? 0x54 : 0x50);
                            uint32_t error;

                            pid |= valid ? (prs ? 0x80 : 8) : 0;
                            qtest_writel(s, field, 0x00ff00ff & ~(1U << (id + (read ? 0 : 16))));
                            qtest_writel(s, b + 0x104, read ? 0x1234 : 0);
                            qtest_writel(s, ram, read ? 0xa5a5a5a5 : 0x1234);
                            error = apu_dma_move(s, unit, 1 | (pid << 16),
                                read ? b + 0x104 : ram, read ? ram : b + 0x104);
                            g_assert_cmphex(error, ==, valid ? 1U << (read ? 16 : 17) : 0);
                            g_assert_cmphex(qtest_readl(s, read ? ram : b + 0x104), ==,
                                !valid ? 0x1234 : read ? 0xa5a5a5a5 : 0);
                            qtest_writel(s, field, 0x00ff00ff);
                        }
                    }
                }
            }
            /* A denied RXEXIT read must leave its data available to the next
             * authorized DMA request, not just report SER after popping it. */
            qtest_writel(s, b + 0x104, 0);
            qtest_writel(s, ram, 0x1234);
            g_assert_cmphex(apu_dma_move(s, unit, 0, ram, b + 0x104), ==, 1U << 17);
            g_assert_cmphex(qtest_readl(s, b + 0x104), ==, 0);
            qtest_writel(s, ram, 1);
            g_assert_cmphex(apu_dma_move(s, unit, 0, ram, b + 0x140), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x140) & 1, ==, 1);
            qtest_writel(s, b + 0x150, 1);
            qspi_test_clock(s);
            qtest_writel(s, b, 0);
            qtest_writel(s, b + 0x114, 0);
            qtest_writel(s, b + 0x15c, 1 | (7U << 23));
            qtest_writel(s, b + 0x110, 0x21004000);
            qtest_writel(s, b + 0x160, 0x5a);
            qtest_clock_step(s, 10000);
            g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00000, ==, 1U << 20);
            qtest_writel(s, b + 0x48, 1U << 28);
            qtest_writel(s, b + 0x4c, 0);
            qtest_writel(s, ram, 0xabcdef01);
            g_assert_cmphex(apu_dma_move(s, unit, 1, b + 0x180, ram), ==, 1U << 16);
            g_assert_cmphex(qtest_readl(s, ram), ==, 0xabcdef01);
            g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00000, ==, 1U << 20);
            qtest_writel(s, b + 0x48, UINT32_MAX);
            qtest_writel(s, b + 0x4c, 0xff);
            g_assert_cmphex(apu_dma_move(s, unit, 1, b + 0x180, ram), ==, 0);
            g_assert_cmphex(qtest_readl(s, ram), ==, 0x5a);
            g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00000, ==, 0);
        }
    }
    qtest_quit(s);
}

static void qspi_debug_fill(QTestState *s, unsigned unit)
{
    uint64_t b = 0xf4401000 + unit * 0x200;

    qtest_writel(s, b, 0);
    qtest_writel(s, b + 0x15c, (31U << 23) | 1);
    qtest_writel(s, b + 0x160, 0x1234abcd);
    qtest_writel(s, b + 0x15c, (31U << 23) | 1);
    qtest_writel(s, b + 0x160, 0x11223344);
    qtest_writel(s, b + 0x110, 0x21004000);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00000, ==, 2U << 20);
}

static void test_qspi_debug_read(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t ram = 0xb0408000;
    const MemTxAttrs debug[] = {
        { .requester_id = 28 },
        { .debug = true, .requester_id = 0, .pid = 0x81 },
        { .unspecified = true },
    };
    uint64_t value;

    qspi_test_clock(s);
    /* The explicit-attribute transport retains scalar width and byte order. */
    qtest_writeq(s, ram, UINT64_C(0x8877665544332211));
    for (unsigned size = 1; size <= 8; size *= 2) {
        uint64_t mask = UINT64_MAX >> (64 - size * 8);

        g_assert_cmphex(qtest_read_attrs(s, ram, size, (MemTxAttrs) { 0 }, &value),
                        ==, MEMTX_OK);
        g_assert_cmphex(value, ==, UINT64_C(0x8877665544332211) & mask);
    }
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;

        qspi_debug_fill(s, unit);
        qtest_writel(s, b + 0x150, 0x9fff);
        for (unsigned alias = 0; alias < 8; alias++) {
            uint64_t port = b + 0x180 + alias * 4;

            for (unsigned size = 1; size <= 4; size *= 2) {
                for (unsigned lane = 0; lane < 4; lane += size) {
                    uint32_t expected = (0x1234abcdU >> (8 * lane)) &
                                        (UINT32_MAX >> (32 - size * 8));

                    for (unsigned mode = 0; mode < ARRAY_SIZE(debug); mode++) {
                        g_assert_cmphex(qtest_read_attrs(s, port + lane, size,
                                                        debug[mode], &value),
                                        ==, MEMTX_OK);
                        g_assert_cmphex(value, ==, expected);
                        g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00400,
                                        ==, 2U << 20);
                    }
                }
            }
        }
        /* Debug attribute normalization must not bypass the Cerberus APU. */
        qtest_writel(s, b + 0x48, ~(1U << 28));
        for (unsigned mode = 0; mode < ARRAY_SIZE(debug); mode++) {
            g_assert_cmphex(qtest_read_attrs(s, b + 0x180, 4, debug[mode], &value),
                            ==, MEMTX_ERROR);
            g_assert_cmphex(qspi_bus_read(s, b + 0x140, 4) & 0xf00000, ==, 2U << 20);
        }
        qtest_writel(s, b + 0x48, UINT32_MAX);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x180, 4,
            (MemTxAttrs) { .memory = true }, &value), ==, MEMTX_ACCESS_ERROR);
        g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00000, ==, 2U << 20);
        /* An ordinary user read consumes one entry; SDMA consumes the next. */
        g_assert_cmphex(qtest_read_attrs(s, b + 0x180, 4,
            (MemTxAttrs) { .user = true, .pid = 0x81 }, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x1234abcd);
        g_assert_cmphex(qtest_readl(s, b + 0x1a0), ==, 0x11223344);
        g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00000, ==, 1U << 20);
        g_assert_cmphex(apu_dma_move(s, unit & 1, 1, b + 0x180, ram), ==, 0);
        g_assert_cmphex(qtest_readl(s, ram), ==, 0x11223344);
        for (unsigned alias = 0; alias < 8; alias++) {
            g_assert_cmphex(qtest_readl(s, b + 0x180 + alias * 4), ==, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00040, ==, 0);
        }
        g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, b + 0x140) & 0x40, ==, 0x40);
    }
    qtest_quit(s);
}

static void test_qspi_debug_read_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-qspi-debug-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    qspi_test_clock(from);
    for (unsigned unit = 0; unit < 8; unit++) {
        qspi_debug_fill(from, unit);
    }
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;

        qtest_writel(from, b + 0x160, 0x55667788);
        g_assert_cmphex(qtest_readl(from, b + 0x180), ==, 0x1234abcd);
        g_assert_cmphex(qtest_readl(from, b + 0x140) & 0xf00000, ==, 2U << 20);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;

        g_assert_cmphex(qtest_readl(to, b + 0x180), ==, 0x1234abcd);
        g_assert_cmphex(qtest_readl(to, b + 0x140) & 0xf00000, ==, 2U << 20);
    }
    qtest_clock_step(to, 100000);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;
        const uint32_t expected[] = { 0x1234abcd, 0x11223344, 0x55667788 };

        g_assert_cmphex(qtest_readl(to, b + 0x140) & 0xf00000, ==, 3U << 20);
        for (unsigned i = 0; i < ARRAY_SIZE(expected); i++) {
            g_assert_cmphex(qtest_readl(to, b + 0x180), ==, expected[i]);
            g_assert_cmphex(qspi_bus_read(to, b + 0x180, 4), ==, expected[i]);
        }
        g_assert_cmphex(qtest_readl(to, b + 0x140) & 0xf00000, ==, 0);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void qspi_expect_prepare(QTestState *s, unsigned unit, bool long_frame,
                                unsigned expect, unsigned divider)
{
    uint64_t b = 0xf4401000 + unit * 0x200;
    uint64_t src = 0xf4432000 + (282 + unit * 5) * 4;

    qtest_writel(s, b, 0);
    qtest_writel(s, b + 0x120, 0);
    qtest_writel(s, b + 0x114, 0x80);
    qtest_writel(s, b + 0x148, 1U << 16);
    qtest_writel(s, src, 0x440 | (1U << 25));
    qtest_writel(s, b + 0x15c, long_frame ? (4U << 23) | (1U << 22) | 1 : 7U << 23);
    qtest_writel(s, b + 0x160, long_frame ? 0x11223344 : 0x55);
    qtest_writel(s, b + 0x110, 0x21004000 | (expect << 10) | divider);
}

static void test_qspi_expect(void)
{
    for (unsigned unit = 0; unit < 8; unit++) {
        /* qtest permits GPIO interception of only one device per process. */
        QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (282 + unit * 5) * 4;
        g_autofree char *path = g_strdup_printf("/machine/soc/qspi%u", unit);

        qspi_test_clock(s);
        qtest_irq_intercept_out_named(s, path, "cs");
        for (unsigned kind = 0; kind < 2; kind++) {
            for (unsigned expect = 0; expect <= 2; expect += 2) {
                for (unsigned divider = 0; divider <= 3; divider += 3) {
                    uint64_t interval = (640ULL << expect) * (divider + 1);

                    qspi_expect_prepare(s, unit, kind, expect, divider);
                    qtest_clock_step_next(s);
                    g_assert_cmphex(qtest_readl(s, b + 0x140) >> 28, ==, 6);
                    g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00000, ==, 1U << 20);
                    g_assert_false(qtest_get_irq(s, 0)); /* SLSO remains asserted. */
                    for (unsigned timeout = 0; timeout < 3; timeout++) {
                        qtest_clock_step(s, interval - 1);
                        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
                        qtest_clock_step(s, 1);
                        g_assert_cmphex(qtest_readl(s, b + 0x140) >> 28, ==, 6);
                        g_assert_cmphex(qtest_readl(s, b + 0x140) & 0x80, ==, 0x80);
                        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
                        g_assert_false(qtest_get_irq(s, 0));
                        qtest_writel(s, src, 0x440 | (1U << 25));
                        /* Leave TO set for one cycle: its event must still repeat. */
                        if (timeout) {
                            qtest_writel(s, b + 0x150, 0x80);
                        }
                    }
                    qtest_writel(s, b + 0x160, 0x66);
                    qtest_clock_step_next(s);
                    g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00000, ==, 2U << 20);
                    g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==,
                                    kind ? 0x11223344 : 0x55);
                    g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0x66);
                    g_assert_cmphex(qtest_readl(s, b + 0x140) >> 28, ==, kind ? 0 : 6);
                    g_assert_cmpint(qtest_get_irq(s, 0), ==, !!kind);
                    if (!kind) {
                        qtest_writel(s, b + 0x15c, (7U << 23) | 1);
                        qtest_writel(s, b + 0x160, 0x77);
                        qtest_clock_step_next(s);
                        g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0x77);
                        g_assert_true(qtest_get_irq(s, 0));
                    }
                    qtest_writel(s, b + 0x110, 0x61004000);
                    qtest_clock_step(s, 10000);
                }
            }
        }
        /* External clock gating preserves EXPECT and suppresses its timeouts. */
        qspi_expect_prepare(s, unit, true, 0, 0);
        qtest_clock_step_next(s);
        uint32_t clock = qtest_readl(s, 0xf0064420);

        qtest_writel(s, 0xf0064420, clock & ~0xf0000U);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x140) >> 28, ==, 6);
        g_assert_false(qtest_get_irq(s, 0));
        qtest_writel(s, 0xf0064420, clock);
        qtest_clock_step(s, 640);
        g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
        qtest_writel(s, b + 0xc, 1);
        qtest_writel(s, b + 0x10, 1);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, b + 0x140), ==, 0);
        g_assert_true(qtest_get_irq(s, 0));
        qtest_quit(s);
    }
}

static void test_qspi_expect_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-qspi-expect-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    qspi_test_clock(from);
    for (unsigned unit = 0; unit < 8; unit++) {
        qspi_expect_prepare(from, unit, true, 2, 0);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1000));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 1889); /* 330 ns word + 2560 ns EXPECT. */
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;

        g_assert_cmphex(qtest_readl(to, b + 0x140) & 0xf0f00080, ==, 0x60100000);
    }
    qtest_clock_step(to, 1);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (282 + unit * 5) * 4;

        g_assert_cmphex(qtest_readl(to, b + 0x140) & 0xf0f00080, ==, 0x60100080);
        g_assert_cmphex(qtest_readl(to, src) & (1U << 24), !=, 0);
        qtest_writel(to, src, 0x440 | (1U << 25));
    }
    qtest_clock_step(to, 2560);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (282 + unit * 5) * 4;

        g_assert_cmphex(qtest_readl(to, src) & (1U << 24), !=, 0);
        qtest_writel(to, b + 0x160, 0x66);
    }
    qtest_clock_step(to, 1000);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;

        g_assert_cmphex(qtest_readl(to, b + 0x140) >> 28, ==, 0);
        g_assert_cmphex(qspi_bus_read(to, b + 0x180, 4), ==, 0x11223344);
        g_assert_cmphex(qspi_bus_read(to, b + 0x180, 4), ==, 0x66);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

/* Queue a complete frame followed by another frame, or a starved long frame.
 * Kinds: 0 short, 1 long, 2 XXL, 3 continuous short, 4 starved long. */
static unsigned qspi_stop_prepare(QTestState *s, unsigned unit, unsigned kind)
{
    uint64_t b = 0xf4401000 + unit * 0x200;
    static const uint32_t bacon[] = {
        (7U << 23) | 1, (4U << 23) | (1U << 22) | 1,
        (1U << 22) | 1, 7U << 23, (4U << 23) | (1U << 22) | 1,
    };

    qtest_writel(s, b, 0);
    qtest_writel(s, b + 0xc, 1);
    qtest_writel(s, b + 0x10, 1);
    qtest_clock_step(s, 1000);
    qtest_writel(s, b + 0x120, 0);
    qtest_writel(s, b + 0x114, 0x80);
    qtest_writel(s, b + 0x148, 1U << 16);
    qtest_writel(s, b + 0x154, 8);
    qtest_writel(s, b + 0x15c, bacon[kind]);
    qtest_writel(s, b + 0x160, kind == 0 || kind == 3 ? 0x55 : 0x11223344);
    if (kind == 1 || kind == 3) {
        if (kind == 3) {
            qtest_writel(s, b + 0x15c, (7U << 23) | 1);
        }
        qtest_writel(s, b + 0x160, 0x66);
    } else if (kind == 2) {
        qtest_writel(s, b + 0x160, 0x55667788);
        qtest_writel(s, b + 0x160, 0x99);
    }
    if (kind != 4) {
        qtest_writel(s, b + 0x15c, (7U << 23) | 1);
        qtest_writel(s, b + 0x160, 0xa5);
    }
    return kind == 2 ? 3 : kind == 1 || kind == 3 ? 2 : 1;
}

static void qspi_stop_payload(QTestState *s, uint64_t b, unsigned kind)
{
    g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==,
                    kind == 0 || kind == 3 ? 0x55 : 0x11223344);
    if (kind == 1 || kind == 3) {
        g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0x66);
    } else if (kind == 2) {
        g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0x55667788);
        g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0x99);
    }
}

static void test_qspi_stop_drain(void)
{
    for (unsigned unit = 0; unit < 8; unit++) {
        QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
        uint64_t b = 0xf4401000 + unit * 0x200;
        g_autofree char *path = g_strdup_printf("/machine/soc/qspi%u", unit);

        qspi_test_clock(s);
        qtest_irq_intercept_out_named(s, path, "cs");
        for (unsigned disable = 0; disable < 2; disable++) {
            for (unsigned kind = 0; kind < 4; kind++) {
                unsigned count = qspi_stop_prepare(s, unit, kind);

                qtest_writel(s, b + 0x110, 0x21004000);
                qtest_clock_step(s, 40);
                qtest_writel(s, disable ? b : b + 0x110,
                             disable ? 1 : 0x20004000);
                g_assert_cmphex(qtest_readl(s, b) & 3, ==, disable);
                g_assert_cmphex(qtest_readl(s, b + 0x140) >> 28, ==, 4);
                g_assert_false(qtest_get_irq(s, 0));
                qtest_clock_step(s, 69);
                g_assert_cmphex(qtest_readl(s, b + 0x140) >> 28, ==, 4);
                g_assert_false(qtest_get_irq(s, 0));
                qtest_clock_step(s, 10000);
                g_assert_cmphex(qtest_readl(s, b) & 3, ==, disable ? 3 : 0);
                g_assert_cmphex(qtest_readl(s, b + 0x110) & (1U << 24), ==, 0);
                g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf0ff01ff,
                                ==, (count << 20) | (2 << 16));
                g_assert_true(qtest_get_irq(s, 0));
                qspi_stop_payload(s, b, kind);
                qtest_writel(s, b, 0);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf0ff0000,
                                ==, 2 << 16);
                qtest_writel(s, b + 0x110, 0x21004000);
                qtest_clock_step(s, 110);
                g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0xa5);
                g_assert_true(qtest_get_irq(s, 0));
            }
            /* Missing data cannot acknowledge disable or finish software PAUSE.
             * Release DISR before refilling; disabled-write semantics are separate. */
            uint64_t src = 0xf4432000 + (282 + unit * 5) * 4;

            qspi_stop_prepare(s, unit, 4);
            qtest_writel(s, src, 0x440 | (1U << 25));
            qtest_writel(s, b + 0x110, 0x21004000);
            qtest_clock_step(s, 40);
            qtest_writel(s, disable ? b : b + 0x110,
                         disable ? 1 : 0x20004000);
            qtest_clock_step(s, 290);
            for (unsigned i = 0; i < 3; i++) {
                qtest_clock_step(s, 640);
                g_assert_cmphex(qtest_readl(s, b) & 3, ==, disable);
                g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf0ff0080,
                                ==, 0x60100080);
                g_assert_false(qtest_get_irq(s, 0));
                /* EXPECT still records timeouts, but a stop request masks
                 * their service output immediately (UM 30.3.4). */
                g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
            }
            qtest_writel(s, b, 0);
            qtest_writel(s, b + 0x160, 0x66);
            qtest_clock_step(s, 110);
            g_assert_cmphex(qtest_readl(s, b + 0x140) >> 28, ==, 0);
            qspi_stop_payload(s, b, 1);
            g_assert_true(qtest_get_irq(s, 0));
        }
        /* Kernel reset can abort a pending drain before DISS is acknowledged. */
        qspi_stop_prepare(s, unit, 4);
        qtest_writel(s, b + 0x110, 0x21004000);
        qtest_writel(s, b, 1);
        qtest_writel(s, b + 0xc, 1);
        qtest_writel(s, b + 0x10, 1);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_cmphex(qtest_readl(s, b + 0x140), ==, 0);
        g_assert_true(qtest_get_irq(s, 0));
        qtest_quit(s);
    }
}

static void test_qspi_stop_drain_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-qspi-stop-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    qspi_test_clock(from);
    for (unsigned unit = 0; unit < 8; unit++) {
        unsigned kind = unit % 4;

        qspi_stop_prepare(from, unit, kind == 3 ? 4 : kind);
    }
    for (unsigned unit = 0; unit < 8; unit++) {
        qtest_writel(from, 0xf4401110 + unit * 0x200, 0x21004000);
    }
    qtest_clock_step(from, 40);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;

        qtest_writel(from, unit % 4 == 2 ? b + 0x110 : b,
                     unit % 4 == 2 ? 0x20004000 : 1);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 68);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;

        g_assert_cmphex(qtest_readl(to, b + 0x140) >> 28, ==, 4);
        g_assert_cmphex(qtest_readl(to, b) & 3, ==, unit % 4 == 2 ? 0 : 1);
    }
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, 0xf4401000), ==, 3);
    g_assert_cmphex(qtest_readl(to, 0xf4401800), ==, 3);
    qtest_clock_step(to, 2000);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;
        unsigned kind = unit % 4;

        if (kind == 3) {
            g_assert_cmphex(qtest_readl(to, b), ==, 1);
            g_assert_cmphex(qtest_readl(to, b + 0x140) & 0xf0ff0080, ==, 0x60100080);
            qtest_writel(to, b, 0);
            qtest_writel(to, b + 0x160, 0x66);
            qtest_clock_step(to, 110);
            qspi_stop_payload(to, b, 1);
        } else {
            unsigned count = kind == 2 ? 3 : kind == 1 ? 2 : 1;

            g_assert_cmphex(qtest_readl(to, b), ==, kind == 2 ? 0 : 3);
            g_assert_cmphex(qtest_readl(to, b + 0x110) & (1U << 24), ==, 0);
            g_assert_cmphex(qtest_readl(to, b + 0x140) & 0xf0ff01ff,
                            ==, (count << 20) | (2 << 16));
            qspi_stop_payload(to, b, kind);
            qtest_writel(to, b, 0);
            qtest_writel(to, b + 0x110, 0x21004000);
            qtest_clock_step(to, 110);
            g_assert_cmphex(qspi_bus_read(to, b + 0x180, 4), ==, 0xa5);
        }
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_qspi_request_mask(void)
{
    static const uint32_t events[] = {
        0x200, 0x400, 1, 0x800, 0x1000, 0x8000, 1U << 17, 1U << 21,
    };
    static const unsigned lines[] = { 0, 1, 2, 3, 3, 4, 4, 4 };
    QTestState *s = qtest_init("-machine tc4z");

    qspi_test_clock(s);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (280 + unit * 5) * 4;

        for (unsigned disable = 0; disable < 2; disable++) {
            for (unsigned event = 0; event < ARRAY_SIZE(events); event++) {
                uint32_t flag = events[event];
                uint64_t node = src + lines[event] * 4;
                uint64_t port = b + (event < 6 ? 0x140 : 0x1b8);
                uint32_t strobe = event < 6 ? flag : (flag >> 1) | (flag << 2);

                qtest_writel(s, b, 0);
                qtest_writel(s, b + 0x110, 0x21004000);
                qtest_writel(s, b + 0x114, event < 6 ? flag : 0);
                qtest_writel(s, b + 0x150, 0x9fff);
                qtest_writel(s, b + 0x1b8, 0x00440000);
                qtest_writel(s, node, (1U << 25) | (1U << 28));
                qtest_writel(s, port, strobe);
                g_assert_true(qtest_readl(s, node) & (1U << 24));

                qtest_writel(s, disable ? b : b + 0x110,
                             disable ? 1 : 0x20004000);
                /* Masking the peripheral output cannot clear a pending IR. */
                g_assert_true(qtest_readl(s, node) & (1U << 24));
                qtest_writel(s, node, (1U << 25) | (1U << 28));
                for (unsigned repeat = 0; !disable && repeat < 2; repeat++) {
                    qtest_writel(s, port, strobe);
                    g_assert_true(qtest_readl(s, port) & flag);
                    g_assert_cmphex(qtest_readl(s, node) & 0x09000000, ==, 0);
                }
                /* DISR also blocks kernel writes in hardware. Do not rely
                 * on its still-unimplemented write response here: real
                 * post-DISR events are covered by the drain/DMA fixtures. */
                qtest_writel(s, b, 0);
                /* CLC re-enable leaves EN clear; old events never replay. */
                qtest_writel(s, port, strobe);
                g_assert_cmphex(qtest_readl(s, node) & 0x09000000, ==, 0);
                qtest_writel(s, b + 0x110, 0x21004000);
                g_assert_cmphex(qtest_readl(s, node) & 0x09000000, ==, 0);
                qtest_writel(s, port, strobe);
                g_assert_true(qtest_readl(s, node) & (1U << 24));
            }
        }
    }
    qtest_quit(s);
}

static void test_qspi_request_drain(void)
{
    for (unsigned unit = 0; unit < 8; unit++) {
        QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (280 + unit * 5) * 4;

        qspi_test_clock(s);
        for (unsigned disable = 0; disable < 2; disable++) {
            for (unsigned kind = 0; kind < 5; kind++) {
                unsigned count = qspi_stop_prepare(s, unit, kind);

                /* RX single-move mode also generates events on FIFO reads. */
                qtest_writel(s, b + 0x114,
                             0x40009fff | (5U << 22) | (4U << 25));
                qtest_writel(s, b + 0x110, 0x21004000);
                qtest_clock_step(s, 40);
                for (unsigned line = 0; line < 5; line++) {
                    qtest_writel(s, src + line * 4, (1U << 25) | (1U << 28));
                }
                qtest_writel(s, disable ? b : b + 0x110,
                             disable ? 1 : 0x20004000);
                /* The frame is still active, DISS has not acknowledged. */
                g_assert_cmphex(qtest_readl(s, b) & 3, ==, disable);
                g_assert_cmphex(qtest_readl(s, b + 0x140) >> 28, ==, 4);
                qtest_clock_step(s, 10000);
                g_assert_true(qtest_readl(s, b + 0x140) & 0x400);
                g_assert_cmphex((qtest_readl(s, b + 0x140) >> 20) & 15,
                                ==, count);
                if (kind == 4) {
                    g_assert_true(qtest_readl(s, b + 0x140) & 0x80);
                    g_assert_cmphex(qtest_readl(s, b) & 3, ==, disable);
                    /* Empty RX before resuming: single-move mode requests
                     * only on an empty-to-nonempty receive transition. */
                    g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==,
                                    0x11223344);
                } else {
                    qspi_stop_payload(s, b, kind);
                    g_assert_cmphex(qtest_readl(s, b) & 3, ==, disable ? 3 : 0);
                }
                for (unsigned line = 0; line < 5; line++) {
                    g_assert_cmphex(qtest_readl(s, src + line * 4) & 0x09000000,
                                    ==, 0);
                }
                qtest_writel(s, b, 0);
                qtest_writel(s, b + 0x110, 0x21004000);
                if (kind == 4) {
                    qtest_writel(s, b + 0x160, 0x66);
                }
                qtest_clock_step(s, 1000);
                g_assert_true(qtest_readl(s, src + 4) & (1U << 24));
                if (kind == 4) {
                    g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0x66);
                } else {
                    g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0xa5);
                }
            }
        }
        qtest_quit(s);
    }
}

static void test_qspi_request_dma(void)
{
    for (unsigned unit = 0; unit < 8; unit++) {
        QTestState *s = qtest_init("-machine tc4z");
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (281 + unit * 5) * 4;
        uint64_t dma = 0xf4410000, ch = dma + 0x2000;

        qspi_test_clock(s);
        qtest_writel(s, dma, 0);
        dma_test_config(s, dma, 0, 1, 0x00100088);
        qtest_writel(s, ch + 8, b + 0x180);
        qtest_writel(s, ch + 0x14, 0x00300001);
        qtest_writel(s, 0xb0480100, 0xa5a5a5a5);
        qtest_writel(s, dma + 0x1e00, 1U << 16);
        qtest_writel(s, src, (1U << 23) | (7U << 12));
        qtest_writel(s, b, 0);
        qtest_writel(s, b + 0x114, 0x40000400);
        qtest_writel(s, b + 0x120, 0);
        qtest_writel(s, b + 0x15c, 1 | (15U << 23));
        /* A flagged event in PAUSE must not make DMA read an empty FIFO. */
        qtest_writel(s, b + 0x140, 0x400);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0xa5a5a5a5);
        g_assert_cmphex(qtest_readl(s, b + 0x140) & 0x440, ==, 0x400);
        qtest_writel(s, b + 0x110, 0x21004000);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0xa5a5a5a5);
        qtest_writel(s, b + 0x160, 0x1234);
        qtest_clock_step(s, 10000);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0xa5a51234);
        qtest_writel(s, b + 0x160, 0x5678);
        qtest_writel(s, b, 1);
        /* Completion after DISR stores RX data, but must not trigger DMA. */
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf00400, ==, 0x100400);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0xa5a51234);
        qtest_writel(s, b, 0);
        qtest_writel(s, b + 0x110, 0x21004000);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0xa5a51234);
        /* Software may explicitly request service after RUN is restored. */
        qtest_writel(s, b + 0x140, 0x400);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x56781234);
        g_assert_cmphex(qtest_readl(s, b + 0x140) & 0x1ff, ==, 0);
        qtest_quit(s);
    }
}

static void test_qspi_request_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-qspi-request-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    qspi_test_clock(from);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (280 + unit * 5) * 4;

        qspi_stop_prepare(from, unit, 4);
        qtest_writel(from, b + 0x114, 0x480);
        qtest_writel(from, b + 0x110, 0x21004000);
        qtest_writel(from, b + 0x140, 0x400);
        qtest_writel(from, (unit & 1) ? b : b + 0x110,
                     (unit & 1) ? 1 : 0x20004000);
        /* Retain a previously pending RX request for half of the units. */
        if (unit & 2) {
            qtest_writel(from, src + 4, 1U << 25);
        }
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 2000);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (280 + unit * 5) * 4;

        g_assert_cmphex(qtest_readl(to, b + 0x140) >> 28, ==, 6);
        g_assert_cmphex(qtest_readl(to, b + 0x140) & 0x480, ==, 0x480);
        g_assert_cmphex(qtest_readl(to, src + 4) & 0x09000000,
                        ==, (unit & 2) ? 0 : 1U << 24);
        g_assert_cmphex(qtest_readl(to, src + 8) & 0x09000000, ==, 0);
        qtest_writel(to, src + 4, 1U << 25);
        qtest_writel(to, b, 0);
        qtest_writel(to, b + 0x110, 0x21004000);
        g_assert_false(qtest_readl(to, src + 4) & (1U << 24));
        qtest_writel(to, b + 0x160, 0x66);
        qtest_clock_step(to, 110);
        g_assert_true(qtest_readl(to, src + 4) & (1U << 24));
        qspi_stop_payload(to, b, 1);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void qspi_clock_prepare(QTestState *s, unsigned unit, bool expect)
{
    uint64_t b = 0xf4401000 + unit * 0x200;

    qtest_writel(s, b, 0);
    qtest_writel(s, b + 0xc, 1);
    qtest_writel(s, b + 0x10, 1);
    qtest_clock_step(s, 1000);
    qtest_writel(s, b + 0x120, 0);
    qtest_writel(s, b + 0x114, 0x80);
    qtest_writel(s, b + 0x148, 1U << 16);
    qtest_writel(s, b + 0x15c, (7U << 23) | !expect);
    qtest_writel(s, b + 0x160, 0x55);
    qtest_writel(s, 0xf4432000 + (282 + unit * 5) * 4, 0x440 | (1U << 25));
}

static void test_qspi_clock_progress(void)
{
    for (unsigned unit = 0; unit < 8; unit++) {
        QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
        uint64_t b = 0xf4401000 + unit * 0x200;
        uint64_t src = 0xf4432000 + (282 + unit * 5) * 4;
        g_autofree char *path = g_strdup_printf("/machine/soc/qspi%u", unit);

        qspi_test_clock(s);
        qtest_irq_intercept_out_named(s, path, "cs");
        uint32_t ccu = qtest_readl(s, 0xf0064420);

        for (unsigned expect = 0; expect < 2; expect++) {
            for (unsigned gate = 0; gate < 2; gate++) {
                uint64_t remaining = (expect ? 585 : 55) * (gate ? 1 : 2);

                qtest_writel(s, 0xf0064420, ccu);
                qspi_clock_prepare(s, unit, expect);
                qtest_writel(s, b + 0x110, 0x21004000);
                if (expect) {
                    qtest_clock_step(s, 90);
                }
                qtest_clock_step(s, 55); /* Includes half a 100 MHz cycle. */
                g_assert_false(qtest_get_irq(s, 0));
                if (gate) {
                    qtest_writel(s, 0xf0064420, ccu & ~0xf0000U);
                    qtest_clock_step(s, 10000);
                    g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf0f00080,
                                    ==, expect ? 0x60100000 : 0x40000000);
                    qtest_writel(s, 0xf0064420, ccu);
                } else {
                    qtest_writel(s, 0xf0064420, (ccu & ~0xf0000U) | 0x20000);
                }
                qtest_clock_step(s, remaining - 1);
                g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf0f00080,
                                ==, expect ? 0x60100000 : 0x40000000);
                qtest_clock_step(s, 1);
                g_assert_cmphex(qtest_readl(s, b + 0x140) & 0xf0f00080,
                                ==, expect ? 0x60100080 : 0x00100000);
                g_assert_cmpint(qtest_get_irq(s, 0), ==, !expect);
                g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0x55);
                if (expect) {
                    /* The following period starts at the new frequency. */
                    qtest_writel(s, src, 0x440 | (1U << 25));
                    qtest_clock_step(s, (gate ? 640 : 1280) - 1);
                    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
                    qtest_clock_step(s, 1);
                    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
                }
            }
        }
        /* Repeated gating must not add a fresh word's delay each time. */
        qtest_writel(s, 0xf0064420, ccu);
        qspi_clock_prepare(s, unit, false);
        qtest_writel(s, b + 0x110, 0x21004000);
        qtest_writel(s, b, 1); /* Also retain a pending CLC drain. */
        for (unsigned i = 0; i < 5; i++) {
            qtest_clock_step(s, 11);
            qtest_writel(s, 0xf0064420, ccu & ~0xf0000U);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, b), ==, 1);
            g_assert_false(qtest_get_irq(s, 0));
            qtest_writel(s, 0xf0064420, ccu);
        }
        qtest_clock_step(s, 54);
        g_assert_cmphex(qtest_readl(s, b), ==, 1);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_true(qtest_get_irq(s, 0));
        g_assert_cmphex(qspi_bus_read(s, b + 0x180, 4), ==, 0x55);
        qtest_quit(s);
    }
}

static void qspi_clock_progress_migrate(bool legacy)
{
    for (unsigned gated = 0; gated < (legacy ? 1 : 2); gated++) {
        g_autofree char *directory = g_dir_make_tmp("tc4z-qspi-clock-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        const char *args = "-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off";
        QTestState *from = legacy ? tc4z_migration_source_init("QTEST_QEMU_BINARY_OLD", args,
                                                  NULL, true) : qtest_init(args);
        QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

        qspi_test_clock(from);
        uint32_t ccu = qtest_readl(from, 0xf0064420);

        for (unsigned unit = 0; unit < 8; unit++) {
            qspi_clock_prepare(from, unit, unit & 1);
        }
        for (unsigned unit = 1; unit < 8; unit += 2) {
            qtest_writel(from, 0xf4401110 + unit * 0x200, 0x21004000);
        }
        qtest_clock_step(from, 90);
        for (unsigned unit = 0; unit < 8; unit += 2) {
            qtest_writel(from, 0xf4401110 + unit * 0x200, 0x21004000);
        }
        uint64_t now = qtest_clock_step(from, 55);

        if (gated) {
            qtest_writel(from, 0xf0064420, ccu & ~0xf0000U);
            now = qtest_clock_step(from, 10000);
        }
        qtest_clock_set(to, now);
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        qtest_writel(to, 0xf0064420, (ccu & ~0xf0000U) | 0x20000);
        qtest_clock_step(to, 109);
        for (unsigned unit = 0; unit < 8; unit++) {
            g_assert_cmphex(qtest_readl(to, 0xf4401140 + unit * 0x200) & 0xf0f00080,
                            ==, unit & 1 ? 0x60100000 : 0x40000000);
        }
        qtest_clock_step(to, 1);
        for (unsigned unit = 0; unit < 8; unit += 2) {
            g_assert_cmphex(qtest_readl(to, 0xf4401140 + unit * 0x200) & 0xf0f00080,
                            ==, 0x00100000);
            g_assert_cmphex(qspi_bus_read(to, 0xf4401180 + unit * 0x200, 4), ==, 0x55);
        }
        qtest_clock_step(to, 1059);
        for (unsigned unit = 1; unit < 8; unit += 2) {
            g_assert_cmphex(qtest_readl(to, 0xf4401140 + unit * 0x200) & 0x80, ==, 0);
        }
        qtest_clock_step(to, 1);
        for (unsigned unit = 1; unit < 8; unit += 2) {
            g_assert_cmphex(qtest_readl(to, 0xf4401140 + unit * 0x200) & 0xf0f00080,
                            ==, 0x60100080);
            g_assert_cmphex(qspi_bus_read(to, 0xf4401180 + unit * 0x200, 4), ==, 0x55);
        }
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

static void test_qspi_clock_progress_migration(void)
{
    qspi_clock_progress_migrate(false);
}

static void test_qspi_clock_progress_legacy(void)
{
    if (!g_getenv("QTEST_QEMU_BINARY_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_OLD is required for legacy QSPI migration");
        return;
    }
    qspi_clock_progress_migrate(true);
}

static void test_dma_rp_apu(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    static const uint32_t reset[] = {
        0x10000003, 0, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
    };

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, base, 0);
        for (unsigned p = 0; p < (unit ? 8 : 16); p++) {
            uint64_t rp = base + 0x1000 + p * 0x80;
            uint64_t ch = base + 0x2000 + p * 8 * 0x20;

            for (unsigned r = 0; r < 6; r++) {
                g_assert_cmphex(qtest_readl(s, rp + r * 4), ==, reset[r]);
            }
            qtest_writel(s, base + 0x1800 + p * 8 * 4, 0x10 | p);
            qtest_writel(s, rp + 0x38, 0x12340000 | p);
            qtest_writel(s, ch + 8, 0xb0400000 | p);
            qtest_writel(s, rp, 0); /* Revoke debugger write, preserve read. */
            qtest_writel(s, rp + 0x38, UINT32_MAX);
            qtest_writel(s, ch + 8, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, rp + 0x38), ==, 0x12340000 | p);
            g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xb0400000 | p);
            /* Configuration lies outside the RP APU and can restore access. */
            qtest_writel(s, rp, 1U << 28);
            qtest_writel(s, rp + 0x38, 0x56780000 | p);
            qtest_writel(s, ch + 8, 0xb0480000 | p);
            g_assert_cmphex(qtest_readl(s, rp + 0x38), ==, 0x56780000 | p);
            g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0xb0480000 | p);
            qtest_writel(s, rp + 4, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, rp + 4), ==, 0xff);
            qtest_writel(s, rp + 0x10, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, rp + 0x10), ==, 0x00ff00ff);
        }
    }
    qtest_quit(s);
}

static void test_dma_clock_access(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    uint32_t clock = qtest_readl(s, 0xf0064410) & ~0x1f000000U;

    qtest_writel(s, 0xf0064410, clock | (2U << 24));
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        g_assert_cmphex(qtest_readl(s, base), ==, 3);
        qtest_writel(s, base + 0x11b0, 0x80000001);
        qtest_writel(s, base, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x11b0), ==, 1);
        qtest_writel(s, base + 0x11b0, 0x80000001);
        qtest_writel(s, base + 0x1814, 0x13);
        qtest_writel(s, base + 0x20a8, 0xb0400100);
        qtest_writel(s, base + 0x11b8, 0x12345678);
        qtest_writel(s, base + 0x80, 0);
        qtest_writel(s, base, 1);
        qtest_writel(s, base + 0x11b0, 0);
        qtest_writel(s, base + 0x1814, 0);
        qtest_writel(s, base + 0x20a8, 0);
        qtest_writel(s, base + 0x11b8, 0);
        qtest_writel(s, base + 0x80, 0xfffffff0);
        /* Configuration remains reachable, subject to its own PROT. */
        qtest_writel(s, base + 0x1180, 0x10000001);
        g_assert_cmphex(qtest_readl(s, base + 0x1180), ==, 0x10000001);
        g_assert_cmphex(qtest_readl(s, base + 0x28), ==, 0x4c000000);
        qtest_clock_step(s, 500);
        qtest_writel(s, base, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x80), ==, 25);
        g_assert_cmphex(qtest_readl(s, base + 0x11b0), ==, 0x80000001);
        g_assert_cmphex(qtest_readl(s, base + 0x1814), ==, 0x13);
        g_assert_cmphex(qtest_readl(s, base + 0x20a8), ==, 0xb0400100);
        g_assert_cmphex(qtest_readl(s, base + 0x11b8), ==, 0x12345678);
        qtest_writel(s, base, 1);
        qtest_writel(s, base + 0x24, 12);
        qtest_writel(s, base, 0);
        g_assert_cmphex(qtest_readl(s, base), ==, 3);
    }
    qtest_quit(s);
}

static void test_dma_clock_access_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-dma-clock-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    qtest_writel(from, 0xf0064410,
                 (qtest_readl(from, 0xf0064410) & ~0x1f000000U) | (2U << 24));
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        qtest_writel(from, base, 0);
        qtest_writel(from, base + 0x11b8, 0x12345678 + unit);
        qtest_writel(from, base + 0x80, 0x10000000 + unit);
        qtest_writel(from, base, 1);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1003));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        g_assert_cmphex(qtest_readl(to, base), ==, 3);
        qtest_writel(to, base + 0x11b8, 0);
        qtest_writel(to, base, 0);
        g_assert_cmphex(qtest_readl(to, base + 0x11b8), ==, 0x12345678 + unit);
        g_assert_cmphex(qtest_readl(to, base + 0x80), ==, 0x10000032 + unit);
    }
    qtest_clock_step(to, 17);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmphex(qtest_readl(to, 0xf4410080 + unit * 0x4000), ==,
                        0x10000033 + unit);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_dma_access_width(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t offsets[] = { 0x80, 0x11b0, 0x1814 };
    const uint32_t values[] = { 0x89abcdef, 0x850b0001, 0x13 };

    /* Stop fSTM, preserving a nontrivial value in all TIME byte lanes. */
    qtest_writel(s, 0xf0064410, 0x00111102);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;

        /* Identification is immutable and accessible before enabling CLC. */
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x0087c005);
        g_assert_cmphex(qtest_readb(s, base + 8), ==, 5);
        g_assert_cmphex(qtest_readw(s, base + 10), ==, 0x87);
        qtest_writel(s, base + 8, 0);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x0087c005);
        qtest_writel(s, base, 0);
        for (unsigned r = 0; r < ARRAY_SIZE(offsets); r++) {
            uint64_t address = base + offsets[r];

            qtest_writel(s, address, values[r]);
            for (unsigned lane = 0; lane < 4; lane++) {
                g_assert_cmphex(qtest_readb(s, address + lane), ==,
                                (values[r] >> (lane * 8)) & 0xff);
                qtest_writeb(s, address + lane, 0);
                g_assert_cmphex(qtest_readl(s, address), ==, values[r]);
            }
            for (unsigned lane = 0; lane < 4; lane += 2) {
                g_assert_cmphex(qtest_readw(s, address + lane), ==,
                                (values[r] >> (lane * 8)) & 0xffff);
                qtest_writew(s, address + lane, 0);
                g_assert_cmphex(qtest_readl(s, address), ==, values[r]);
            }
        }
        for (unsigned p = 0; p < 2; p++) {
            uint64_t prot = base + (p ? 0x11a0 : 0x24);

            qtest_writel(s, prot, 0x80300000);
            qtest_writeb(s, prot + 3, 0xdc); /* TAG28, retain unwritten PRS. */
            g_assert_cmphex(qtest_readl(s, prot), ==, 0x5c300000);
            qtest_writeb(s, prot, 12);
            g_assert_cmphex(qtest_readl(s, prot), ==, 0x5c300004);
            qtest_writew(s, prot, 9);
            g_assert_cmphex(qtest_readl(s, prot), ==, 0x5c300001);
            qtest_writeb(s, prot + 2, 0); /* No OWEN: owner fields unchanged. */
            g_assert_cmphex(qtest_readl(s, prot), ==, 0x5c300001);
            g_assert_cmphex(qtest_readb(s, prot + 3), ==, 0x5c);
            g_assert_cmphex(qtest_readw(s, prot + 2), ==, 0x5c30);
            qtest_writel(s, prot, 12);
        }
        /* Read permission remains unrestricted after configuration locks. */
        g_assert_cmphex(qtest_readb(s, base + 0x83), ==, 0x89);
        g_assert_cmphex(qtest_readw(s, base + 0x11b2), ==, 0x850b);
        g_assert_cmphex(qtest_readb(s, base + 0x1814), ==, 0x13);
    }
    qtest_quit(s);
}

static void test_dma_channel_assignment(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;
        uint64_t hrr = base + 0x1800, tsr = base + 0x1e00;

        qtest_writel(s, base, 0);
        qtest_writel(s, hrr, unit ? 0x18 : 0x1f);
        g_assert_cmphex(qtest_readl(s, hrr), ==, unit ? 0 : 0x1f);
        qtest_writel(s, hrr, 0);
        dma_test_config(s, base, 0, 1 | (2U << 21), 0x08000088);
        qtest_writel(s, hrr, 0x11);
        g_assert_cmphex(qtest_readl(s, hrr), ==, 0x10);
        qtest_writel(s, tsr, 1U << 16);
        qtest_writel(s, hrr, 0);
        g_assert_cmphex(qtest_readl(s, hrr), ==, 0x10);
        qtest_writel(s, tsr, 1U << 17);
        qtest_writel(s, base + 0x201c, 1U << 31);
        qtest_writel(s, tsr, 1U << 8); /* Halt retains the pending request. */
        qtest_writel(s, hrr, 0);
        g_assert_cmphex(qtest_readl(s, hrr), ==, 0x10);
        qtest_writel(s, tsr, 1U << 24);
        qtest_clock_step(s, 1000);
        qtest_writel(s, hrr, 0);
        g_assert_cmphex(qtest_readl(s, hrr), ==, 0);
        qtest_writel(s, hrr, 0x11);
        g_assert_cmphex(qtest_readl(s, hrr), ==, 0x11);
        qtest_writel(s, base + 0x10a0, 0xc0000000); /* CPU0, not TAG28. */
        qtest_writel(s, hrr, 0);
        qtest_writel(s, base + 0x1a00, 1);
        g_assert_cmphex(qtest_readl(s, hrr), ==, 0x11);
        g_assert_cmphex(qtest_readl(s, base + 0x1a00), ==, 0);
    }
    qtest_system_reset(s);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t base = 0xf4410000 + unit * 0x4000;
        unsigned count = unit ? 8 : 16;

        qtest_writel(s, base, 0);
        for (unsigned p = 0; p < count; p++) {
            qtest_writel(s, base + 0x1020 + p * 0x80,
                         p == count - 1 ? 0xdc00000c : 0xc0000000);
        }
        /* HRPV=0 -> HRPV=0 requires any unlocked RP owner, not merely
         * the owner encoded by the ignored HRP field in the write data. */
        qtest_writel(s, base + 0x1800, 7);
        g_assert_cmphex(qtest_readl(s, base + 0x1800), ==, 0);
        qtest_writel(s, base + 0x1020 + (count - 1) * 0x80, 9);
        qtest_writel(s, base + 0x1800, 7);
        g_assert_cmphex(qtest_readl(s, base + 0x1800), ==, 7);
    }
    qtest_quit(s);
}

static void test_dma_rp_apu_masters(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t ram = 0xb0400100, value = 0x12345678, initial = 0x34567890;

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t peer = 0xf4410000 + (unit ^ 1) * 0x4000;
        uint64_t rp = peer + 0x1100; /* RP2, separate from mover RP3. */

        qtest_writel(s, peer, 0);
        for (unsigned read = 0; read < 2; read++) {
            for (unsigned tagoff = 0; tagoff < 8; tagoff++) {
                unsigned tag = (unit ? 32 : 16) + tagoff;
                for (unsigned allow = 0; allow < 2; allow++) {
                    uint32_t masks[] = { 1U << 28, 0 };
                    uint32_t error;

                    qtest_writel(s, rp, 1U << 28);
                    qtest_writel(s, rp + 8, 1U << 28);
                    qtest_writel(s, rp + 0x38, initial);
                    qtest_writel(s, ram, value);
                    masks[tag / 32] |= allow ? 1U << (tag & 31) : 0;
                    qtest_writel(s, rp + (read ? 8 : 0), masks[0]);
                    qtest_writel(s, rp + (read ? 12 : 4), masks[1]);
                    error = apu_dma_move(s, unit, 1 | (tagoff << 24),
                                        read ? rp + 0x38 : ram, read ? ram : rp + 0x38);
                    g_assert_cmphex(error, ==, allow ? 0 : 1U << (read ? 16 : 17));
                    g_assert_cmphex(qtest_readl(s, read ? ram : rp + 0x38), ==,
                                    allow ? (read ? initial : value) : (read ? value : initial));
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_cpu_apu(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    uint64_t cpu = CPU_BASE(1), isp = cpu + 0x1fe28;
    const uint32_t ram = 0xb0400100, value = 0x12345678, before = 0x34567890;

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t dma = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, dma, 0);
        g_assert_cmphex(qtest_readl(s, dma + 0x1030), ==, 1);
        for (unsigned tagoff = 0; tagoff < 8; tagoff++) {
            for (unsigned read = 0; read < 2; read++) {
                for (unsigned allow = 0; allow < 2; allow++) {
                    unsigned tag = (unit ? 32 : 16) + tagoff;
                    uint32_t masks[] = { 0x10000000, 0 };
                    unsigned first = read ? 8 : 0;
                    uint32_t err;

                    /* Keep the debugger TAG, grant only this DMA TAG. */
                    masks[tag / 32] |= allow ? 1U << (tag & 31) : 0;
                    qtest_writel(s, cpu + 0xe0a0, 0x10000000);
                    qtest_writel(s, cpu + 0xe0a8, 0x10000000);
                    qtest_writel(s, isp, before);
                    qtest_writel(s, ram, value);
                    qtest_writel(s, cpu + 0xe0a0 + first, masks[0]);
                    qtest_writel(s, cpu + 0xe0a4 + first, masks[1]);
                    err = apu_dma_move(s, unit, 1 | (tagoff << 24),
                                       read ? isp : ram, read ? ram : isp);
                    g_assert_cmphex(err, ==, allow ? 0 : 1U << (read ? 16 : 17));
                    g_assert_cmphex(qtest_readl(s, read ? ram : isp), ==,
                                    allow ? (read ? before : value) : (read ? value : before));
                }
            }
        }
        for (unsigned read = 0; read < 2; read++) {
            for (unsigned field = 0; field < 2; field++) {
                for (unsigned valid = 0; valid < 2; valid++) {
                    for (unsigned allow = 0; allow < 2; allow++) {
                        uint32_t mode = 1 | ((5 | (valid << 3)) << (16 + field * 4));
                        uint32_t perm = 1U << ((read ? 0 : 16) + (allow ? 5 : 4));
                        uint32_t err;

                        for (unsigned r = 0; r < 4; r++) {
                            qtest_writel(s, cpu + 0xe0a0 + r * 4, UINT32_MAX);
                        }
                        qtest_writel(s, cpu + 0xe0b0, 0x00ff00ff);
                        qtest_writel(s, cpu + 0xe0b4, 0x00ff00ff);
                        qtest_writel(s, cpu + 0xe0b0 + field * 4, perm);
                        qtest_writel(s, isp, before);
                        qtest_writel(s, ram, value);
                        err = apu_dma_move(s, unit, mode, read ? isp : ram, read ? ram : isp);
                        g_assert_cmphex(err, ==, allow || !valid ? 0 : 1U << (read ? 16 : 17));
                        g_assert_cmphex(qtest_readl(s, read ? ram : isp), ==,
                            allow || !valid ? (read ? before : value) : (read ? value : before));
                    }
                }
            }
            /* Supervisor is required for HRA writes, not for reads. */
            qtest_writel(s, isp, before);
            qtest_writel(s, ram, value);
            g_assert_cmphex(apu_dma_move(s, unit, 0, read ? isp : ram, read ? ram : isp),
                            ==, read ? 0 : 1U << 17);
        }
    }
    /* Non-CS DMA cannot accept CheckSec. MODE.CS must not bypass the
     * CPUcs-owned PROTCSE configuration and manufacture a secure master. */
    qtest_writel(s, cpu + 0xe088, 13);
    qtest_writel(s, cpu + 0xe088, 10);
    qtest_writel(s, cpu + 0xe0a0, 0x10000000);
    qtest_writel(s, cpu + 0xe088, 11);
    qtest_writel(s, ram, 13);
    g_assert_cmphex(apu_dma_move(s, 0, 1, ram, cpu + 0xe088), ==, 1U << 17);
    g_assert_cmphex(qtest_readl(s, cpu + 0xe088), ==, 3);
    g_assert_cmphex(qtest_readl(s, cpu + 0xe600), ==, UINT32_MAX);
    g_assert_cmphex(apu_dma_move(s, 0, 3, ram, cpu + 0xe088), ==, 1U << 17);
    g_assert_cmphex(qtest_readl(s, 0xf44111b0), ==, 0x80000001);
    g_assert_cmphex(qtest_readl(s, cpu + 0xe088), ==, 3);
    g_assert_cmphex(qtest_readl(s, cpu + 0xe600), ==, UINT32_MAX);
    qtest_quit(s);
}

static void test_stm_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core);
        const uint64_t initial = 0x1122334455667788ULL;

        g_assert_cmphex(qtest_readl(s, base + 0xe0d8), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0xe0e0), ==, 0x10000003);
        g_assert_cmphex(qtest_readl(s, base + 0xe720), ==, 0x10000003);
        qtest_writel(s, base + 0xe0a0, 0); /* Revoke P0, leave P1 enabled. */
        qtest_writel(s, base, 1);
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
        qtest_writel(s, base + 0x120, 0x55667788);
        g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x55667788);
        qtest_writel(s, base + 0xe0a0, 0x10000003);
        qtest_writel(s, base + 0xe0e0, 0); /* Revoke P1, leave P0 enabled. */
        qtest_writel(s, base + 0x120, 0xaabbccdd);
        g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x55667788);
        qtest_writel(s, base, 1);
        g_assert_cmphex(qtest_readl(s, base), ==, 3);
        qtest_writel(s, base + 0xe0a8, 0); /* P0 reads also check TAG28. */
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
        qtest_writel(s, base + 0xe0a8, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base), ==, 3);
        qtest_writel(s, base, 0);
        qtest_writel(s, base + 0xe0e8, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0);
        qtest_writel(s, base + 0xe0e8, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x55667788);
        qtest_writel(s, base + 0xe0e0, 0x10000003);
        /* Counter writes are one 64-bit transaction; low/high words reject. */
        qtest_writeq(s, base + 0x20, initial);
        qtest_writel(s, base + 0x20, 0);
        qtest_writel(s, base + 0x24, 0);
        g_assert_cmphex(qtest_readq(s, base + 0x20), ==, initial);
        g_assert_cmphex(qtest_readl(s, base + 0x24), ==, initial >> 32);
        g_assert_cmphex(qtest_readq(s, base + 0x138), ==, initial);
        qtest_writeq(s, base + 0x120, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x55667788);
        g_assert_cmphex(qtest_readq(s, base + 0x120), ==, 0);
        qtest_writel(s, base + 0xe088, 12);
        qtest_writeq(s, base + 0x20, 0);
        g_assert_cmphex(qtest_readq(s, base + 0x20), ==, initial);
        /* RELTIM has P1+SV+64 access, independently of ABS's SFRSE. */
        qtest_writeq(s, base + 0x138, initial + 1);
        g_assert_cmphex(qtest_readq(s, base + 0x20), ==, initial + 1);
    }
    qtest_quit(s);
}

static void test_stm_apu_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t base = CPU_BASE(3);

    qtest_writel(s, base + 0xe0e0, 0x10000040);
    cpu_prot_set_state(s, base + 0xe0d8, 1);
    qtest_writel(s, base + 0xe0e0, 0x10000080);
    qtest_writel(s, base + 0x120, 0x33445566);
    qtest_writeq(s, base + 0x20, 0x100000123ULL);
    qtest_writel(s, base + 0xd000, 1);
    qtest_writel(s, base + 0xd004, 1);
    wait_kernel_reset(s, 3, 4);
    g_assert_cmphex(qtest_readl(s, base + 0xe0d8), ==, 1);
    g_assert_cmphex(qtest_readl(s, base + 0xe0e0), ==, 0x10000080);
    g_assert_cmphex(qtest_readl(s, base + 0xe720), ==, 0x10000040);
    g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x33445566);
    g_assert_cmpuint(qtest_readq(s, base + 0x20), >=, 0x100000123ULL);
    qtest_writel(s, base + 0xe0d8, 12);
    g_assert_cmphex(qtest_readl(s, base + 0xe720), ==, 0x10000080);
    qtest_writel(s, base + 0xe0a0, 0x10000080);
    cpu_prot_set_state(s, base + 0xe088, 1);
    qtest_writel(s, base + 0xe0a0, 0x10000040);
    smm_trigger_application(s, 0, 3);
    /* The Application domain resets permissions while System-domain STM
     * counter/comparator state keeps running. Both must be checked. */
    g_assert_cmphex(qtest_readl(s, base + 0xe0d8), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0xe0e0), ==, 0x10000003);
    g_assert_cmphex(qtest_readl(s, base + 0xe720), ==, 0x10000003);
    g_assert_cmphex(qtest_readl(s, base + 0xe088), ==, 0);
    g_assert_cmphex(qtest_readl(s, base + 0xe0a0), ==, 0x10000003);
    g_assert_cmphex(qtest_readl(s, base + 0xe600), ==, 0x10000003);
    g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x33445566);
    g_assert_cmpuint(qtest_readq(s, base + 0x20), >=, 0x100000123ULL);
    qtest_system_reset(s);
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0xe0d8), ==, 0);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0xe0e0), ==, 0x10000003);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0xe720), ==, 0x10000003);
    }
    qtest_writel(s, 0xf0060154, 0x10000);
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0xe0d8), ==, 6);
        qtest_writel(s, CPU_BASE(core) + 0xe0e0, 0);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0xe720), ==, 0x10000003);
    }
    qtest_quit(s);
}

static void test_stm_apu_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-stm-apu-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core);

        for (unsigned r = 0; r < 6; r++) {
            qtest_writel(from, base + 0xe0e0 + r * 4, (r + 1) << core);
        }
        cpu_prot_set_state(from, base + 0xe0d8, 1);
        for (unsigned r = 0; r < 6; r++) {
            qtest_writel(from, base + 0xe0e0 + r * 4, (r + 1) << (core + 16));
        }
        qtest_writel(from, base + 0xe0d8, 0xdc000000); /* Owner TAG28. */
    }
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned core = 0; core < 6; core++) {
        uint64_t base = CPU_BASE(core);

        g_assert_cmphex(qtest_readl(to, base + 0xe0d8), ==, 0x5c000001);
        for (unsigned r = 0; r < 6; r++) {
            g_assert_cmphex(qtest_readl(to, base + 0xe720 + r * 4), ==, (r + 1) << core);
            g_assert_cmphex(qtest_readl(to, base + 0xe0e0 + r * 4), ==, (r + 1) << (core + 16));
        }
        qtest_writel(to, base + 0xe0d8, 12);
        for (unsigned r = 0; r < 6; r++) {
            g_assert_cmphex(qtest_readl(to, base + 0xe720 + r * 4), ==, (r + 1) << (core + 16));
        }
    }
    qtest_quit(from);
    qtest_quit(to);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_dma_stm_apu(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t base = CPU_BASE(1);
    const uint32_t ram = 0xb0400100;

    qtest_writel(s, ram, 0x11223344);
    for (unsigned unit = 0; unit < 2; unit++) {
        unsigned tag = (unit ? 32 : 16) + 7;

        qtest_writel(s, base + 0xe0e0, 0x10000003);
        qtest_writel(s, base + 0xe0e4, 0);
        qtest_writel(s, base + 0x120, 0x55667788);
        g_assert_cmphex(apu_dma_move(s, unit, 1 | (7U << 24), ram, base + 0x120),
                        ==, 1U << 17);
        g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x55667788);
        qtest_writel(s, base + 0xe0e0 + (tag / 32) * 4,
                     (tag < 32 ? 0x10000003 : 0) | (1U << (tag & 31)));
        g_assert_cmphex(apu_dma_move(s, unit, 1 | (7U << 24), ram, base + 0x120), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x120), ==, 0x11223344);
        /* Granting P1 never grants the same DMA TAG access to P0 CLC. */
        g_assert_cmphex(apu_dma_move(s, unit, 1 | (7U << 24), ram, base), ==, 1U << 17);
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
    }
    qtest_quit(s);
}

static void test_cpu_kernel_reset_migration(void)
{
    for (unsigned mode = 0; mode < 3; mode++) {
        g_autofree char *directory = g_dir_make_tmp("tc4z-krst-migrate-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = qtest_init("-machine tc4z");
        QTestState *to = qtest_init("-machine tc4z -incoming defer");
        const uint64_t base = CPU_BASE(3) + 0xd000;

        qtest_writel(from, CPU_PC(3), 0xa0012000);
        qtest_writel(from, CPU_BOOTCON(3), 0);
        qtest_writel(from, CPU_BASE(3) + 0x1fe14, 8);
        qtest_writel(from, 0xb0401000, 0x12345678);
        qtest_clock_set(to, qtest_clock_step(from, 137));
        if (mode == 2) {
            qtest_set_irq_in(from, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 1);
            wait_kernel_reset(from, 3, 2);
            qtest_writel(from, base + 8, 1);
            qtest_clock_set(to, 138);
        } else {
            qtest_writel(from, base, 1);
            if (mode == 1) {
                qtest_writel(from, base + 4, 1);
                /* The accepted reset must survive later request-bit writes. */
                qtest_writel(from, base, 0);
                qtest_writel(from, base + 4, 0);
            }
        }
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        if (mode == 0) {
            g_assert_cmphex(qtest_readl(to, base), ==, 1);
            g_assert_cmphex(qtest_readl(to, CPU_PC(3)), ==, 0xa0012000);
            qtest_writel(to, base + 4, 1);
            wait_kernel_reset(to, 3, 4);
        } else if (mode == 1) {
            g_assert_cmphex(qtest_readl(to, base), ==, 0);
            g_assert_cmphex(qtest_readl(to, CPU_PC(3)), ==, 0xa0012000);
            wait_kernel_reset(to, 3, 4);
        } else {
            qtest_set_irq_in(to, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 1);
            g_assert_cmphex(qtest_readl(to, base), ==, 0);
        }
        g_assert_cmphex(qtest_readl(to, CPU_PC(3)), ==, 0xa0010000);
        g_assert_cmphex(qtest_readl(to, CPU_BOOTCON(3)), ==, 1);
        g_assert_cmphex(qtest_readl(to, CPU_BASE(3) + 0x1fe14), ==, 0);
        g_assert_cmphex(qtest_readl(to, 0xb0401000), ==, 0x12345678);
        g_assert_cmpuint(qtest_readl(to, CPU_BASE(3) + 0x20), ==, 6);
        qtest_clock_step(to, 2);
        g_assert_cmpuint(qtest_readl(to, CPU_BASE(3) + 0x20), ==, 7);
        if (mode == 2) {
            g_assert_cmphex(qtest_readl(to, base), ==, 0); /* No reset replay. */
            qtest_set_irq_in(to, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 0);
            qtest_set_irq_in(to, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 1);
            wait_kernel_reset(to, 3, 2);
        }
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

static void test_qspi_protection_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-qspi-prot-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");
    static const uint32_t apu[] = {
        0x10010003, 1, UINT32_MAX, 0x55, 0x00aa0055, 0x005500aa,
    };

    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000ULL + unit * 0x200;

        qtest_writel(from, b, 0);
        for (unsigned i = 0; i < ARRAY_SIZE(apu); i++) {
            qtest_writel(from, b + 0x40 + i * 4, apu[i]);
        }
        qtest_writel(from, b + 0x104, 0x1234);
        qtest_writel(from, b + 0x20, 0xdc00000c);
        qtest_writel(from, b + 0x24, 0xdc00000c);
    }
    qtest_clock_set(to, qtest_clock_step(from, 137));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned unit = 0; unit < 8; unit++) {
        uint64_t b = 0xf4401000ULL + unit * 0x200;

        g_assert_cmphex(qtest_readl(to, b + 8), ==, 0x00c0c006);
        g_assert_cmphex(qtest_readl(to, b + 0x104), ==, 0x1234);
        qtest_writel(to, b, 1);
        g_assert_cmphex(qtest_readl(to, b), ==, 0);
        qtest_writel(to, b + 0x40, 0);
        for (unsigned i = 0; i < ARRAY_SIZE(apu); i++) {
            g_assert_cmphex(qtest_readl(to, b + 0x40 + i * 4), ==, apu[i]);
        }
        g_assert_cmphex(qtest_readl(to, b + 0x20), ==, 0x5c000004);
        g_assert_cmphex(qtest_readl(to, b + 0x24), ==, 0x5c000004);
        qtest_writeb(to, b + 0x24, 9);
        qtest_writel(to, b + 0x40, 1U << 28);
        g_assert_cmphex(qtest_readl(to, b + 0x40), ==, 1U << 28);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_i2c_protection_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-i2c-prot-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");
    static const uint32_t apu[] = {
        0x10010003, 1, UINT32_MAX, 0x55, 0x00aa0055, 0x005500aa,
    };

    for (unsigned unit = 0; unit < 3; unit++) {
        uint64_t b = I2C_BASE(unit) + 0x10000;

        i2c_test_init(from, b - 0x10000);
        for (unsigned i = 0; i < ARRAY_SIZE(apu); i++) {
            qtest_writel(from, b + 0x40 + i * 4, apu[i]);
        }
        qtest_writel(from, b + 0x60, 3);
        qtest_writel(from, b + 0x20, 0xdc00000c);
        qtest_writel(from, b + 0x24, 0xdc00000c);
    }
    qtest_clock_set(to, qtest_clock_step(from, 137));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned unit = 0; unit < 3; unit++) {
        uint64_t b = I2C_BASE(unit) + 0x10000;

        g_assert_cmphex(qtest_readl(to, b + 8), ==, 0x00c2c000);
        g_assert_cmphex(qtest_readl(to, b + 0x60), ==, 3);
        qtest_writel(to, b, 1);
        g_assert_cmphex(qtest_readl(to, b), ==, 0);
        qtest_writel(to, b + 0x40, 0);
        for (unsigned i = 0; i < ARRAY_SIZE(apu); i++) {
            g_assert_cmphex(qtest_readl(to, b + 0x40 + i * 4), ==, apu[i]);
        }
        g_assert_cmphex(qtest_readl(to, b + 0x20), ==, 0x5c000004);
        g_assert_cmphex(qtest_readl(to, b + 0x24), ==, 0x5c000004);
        qtest_writeb(to, b + 0x24, 9);
        qtest_writel(to, b + 0x40, 1U << 28);
        g_assert_cmphex(qtest_readl(to, b + 0x40), ==, 1U << 28);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_qspi_kernel_reset_migration(void)
{
    for (unsigned completed = 0; completed < 2; completed++) {
        g_autofree char *directory = g_dir_make_tmp("tc4z-qspi-krst-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = tc4z_migration_source_init(g_getenv("QTEST_TC4Z_QSPI_LEGACY") ?
            "QTEST_TC4Z_QSPI_LEGACY" : NULL, "-machine tc4z", NULL, true);
        QTestState *to = qtest_init("-machine tc4z -incoming defer");
        const uint64_t b = 0xf4401e00;

        qtest_writel(from, b + 0x40, 0x10000003);
        qtest_writel(from, b + 0x48, UINT32_MAX);
        qtest_writel(from, b + 0x50, 0x00ff00ff);
        qtest_writel(from, b + 0x54, 0x00ff00ff);
        qtest_writel(from, b, 0);
        qtest_writel(from, b + 0x20, 0xc);
        qtest_writel(from, b + 0x20, 9);
        qtest_writel(from, b + 0x148, 0xabcdef01);
        qtest_clock_step(from, 137);
        qtest_writel(from, b + 0xc, 0xf01);
        qtest_writel(from, b + 0x10, 1);
        qtest_clock_set(to, qtest_clock_step(from, completed ? 80 : 40));
        if (completed) {
            qtest_writel(from, b + 0x148, 0x5a5a);
        }
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        if (!completed) {
            g_assert_cmphex(qtest_readl(to, b + 0xc), ==, 0xf01);
            g_assert_cmphex(qtest_readl(to, b + 0x10), ==, 1);
            qtest_clock_step(to, 39);
            g_assert_cmphex(qtest_readl(to, b + 0x14), ==, 0);
            qtest_clock_step(to, 1);
        }
        g_assert_cmphex(qtest_readl(to, b + 0xc), ==, 0xf00);
        g_assert_cmphex(qtest_readl(to, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(to, b + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(to, b + 0x20), ==, 1);
        g_assert_cmphex(qtest_readl(to, b + 0x148), ==, completed ? 0x5a5a : 0);
        qtest_clock_step(to, 80);
        g_assert_cmphex(qtest_readl(to, b + 0x148), ==, completed ? 0x5a5a : 0);
        qtest_writel(to, b + 0x148, 0x12345678);
        qtest_writel(to, b + 0xc, 0xf01);
        qtest_writel(to, b + 0x10, 1);
        qtest_clock_step(to, 80);
        g_assert_cmphex(qtest_readl(to, b + 0x148), ==, 0);
        g_assert_cmphex(qtest_readl(to, b + 0xc), ==, 0xf00);
        g_assert_cmphex(qtest_readl(to, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(to, b + 0x14), ==, 1);
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

static void test_smu_cpu_reset_migration(void)
{
    for (unsigned completed = 0; completed < 2; completed++) {
        g_autofree char *directory = g_dir_make_tmp("tc4z-smu-cpu-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = qtest_init("-machine tc4z");
        QTestState *to = qtest_init("-machine tc4z -incoming defer");
        const uint64_t b = SMU_SAFE(1);

        for (unsigned core = 1; core < 6; core++) {
            qtest_writel(from, CPU_PC(core), 0xa0012000 + core * 0x100);
            qtest_writel(from, CPU_BOOTCON(core), 0);
        }
        qtest_writel(from, 0xb0401000, 0x87654321);
        qtest_clock_step(from, 137);
        smu_config(from, 1, 10, 3, 15);
        qtest_writel(from, b + 0x1c, 0xbc);
        qtest_writel(from, b + 0x14, 0x14u << 19); /* RCS1 selects CPU3/5. */
        qtest_writel(from, b + 0x1c, 0);
        qtest_writel(from, b, 0);
        qtest_writel(from, b, 0x36);
        if (completed) {
            wait_kernel_reset(from, 3, 2);
            wait_kernel_reset(from, 5, 2);
        }
        qtest_clock_set(to, completed ? 139 : 137);
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        if (!completed) {
            g_assert_cmphex(qtest_readl(to, CPU_PC(3)), ==, 0xa0012300);
            wait_kernel_reset(to, 3, 2);
            wait_kernel_reset(to, 5, 2);
        }
        g_assert_cmphex(qtest_readl(to, b + 0x14), ==, 0x14u << 19);
        g_assert_cmphex(qtest_readl(to, b + 0x28), ==, 0x10);
        g_assert_cmphex(qtest_readl(to, SMU_GROUP(1, 10) + 0x18), ==, 8);
        g_assert_cmphex(qtest_readl(to, SMU_GROUP(1, 10) + 0x1c), ==, 8);
        for (unsigned core = 1; core < 6; core++) {
            bool reset = core == 3 || core == 5;

            g_assert_cmphex(qtest_readl(to, CPU_BASE(core) + 0xd000),
                            ==, reset ? 2 : 0);
            g_assert_cmphex(qtest_readl(to, CPU_BOOTCON(core)), ==, reset);
            g_assert_cmphex(qtest_readl(to, CPU_PC(core)), ==,
                            reset ? 0xa0010000 : 0xa0012000 + core * 0x100);
            qtest_writel(to, CPU_BASE(core) + 0xd008, 1);
            qtest_writel(to, CPU_PC(core), 0xa0012000 + core * 0x100);
            qtest_writel(to, CPU_BOOTCON(core), 0);
        }
        g_assert_cmpuint(qtest_readl(to, CPU_BASE(3) + 0x20), ==, 6);
        qtest_writel(to, b, 0x36); /* The restored status blocks re-execution. */
        qtest_clock_step(to, 1);
        g_assert_cmpuint(qtest_readl(to, CPU_BASE(3) + 0x20), ==, 7);
        g_assert_cmphex(qtest_readl(to, CPU_BASE(3) + 0xd000), ==, 0);
        g_assert_cmphex(qtest_readl(to, CPU_BASE(5) + 0xd000), ==, 0);
        g_assert_cmphex(qtest_readl(to, b + 0x28), ==, 0x10);
        qtest_writel(to, b, 5);
        qtest_writel(to, SMU_GROUP(1, 10) + 0x18, 8);
        qtest_writel(to, b, 0x36);
        wait_kernel_reset(to, 3, 2);
        wait_kernel_reset(to, 5, 2);
        g_assert_cmphex(qtest_readl(to, b + 0x28), ==, 0x20);
        g_assert_cmphex(qtest_readl(to, 0xb0401000), ==, 0x87654321);
        g_assert_cmphex(qtest_readl(to, 0xf0060104), ==, 4);
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

static void test_smm_application_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-app-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t base = 0xf0060000;

    qtest_writel(from, 0xf0064200, (1u << 19) | (1u << 16) | 400);
    qtest_writel(from, 0xf0064400, 0x10002);
    qtest_writel(from, base + 0x114, 2u << 24);
    qtest_writel(from, base + 0x128, 0xabcdef01);
    qtest_writel(from, base + 0x110, 1);
    qtest_writel(from, SMU_SAFE(0), 0);
    qtest_writel(from, base + 0xc0, 2);
    qtest_qmp_eventwait(from, "RESET");
    qtest_clock_set(to, qtest_clock_step(from, 137));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, base + 0x104), ==, 0x60);
    g_assert_cmphex(qtest_readl(to, base + 0x128), ==, 0xabcdef01);
    g_assert_cmphex(qtest_readl(to, 0xf0064400), ==, 0x10002);
    g_assert_cmpuint(qtest_readl(to, CPU_BASE(0) + 0x20), ==, 27);
    qtest_clock_step(to, 3);
    g_assert_cmpuint(qtest_readl(to, CPU_BASE(0) + 0x20), ==, 28);
    qtest_writel(to, base + 0xc0, 2);
    qtest_qmp_eventwait(to, "RESET");
    g_assert_cmphex(qtest_readl(to, base + 0x108), ==, 0x20);
    g_assert_cmphex(qtest_readl(to, SMU_SAFE(0) + 0x20), ==, 1);
    g_assert_cmpuint(qtest_readl(to, CPU_BASE(0) + 0x20), ==, 28);
    qtest_clock_step(to, 1000);
    g_assert_cmpuint(qtest_readl(to, CPU_BASE(0) + 0x20), ==, 228);
    qtest_system_reset(to);
    g_assert_cmphex(qtest_readl(to, 0xf0064400), ==, 0x10001);
    g_assert_cmphex(qtest_readl(to, base + 0x128), ==, 0);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_application_time_migration(void)
{
    bool legacy = g_getenv("QTEST_TC4Z_TIME_LEGACY") != NULL;

    for (unsigned gated = 0; gated < 2; gated++) {
        g_autofree char *dir = g_dir_make_tmp("tc4z-time-reset-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_TC4Z_TIME_LEGACY" : NULL,
                                         "-machine tc4z", NULL, true);
        QTestState *to = qtest_init("-machine tc4z -incoming defer");
        int64_t now = application_time_setup(from, gated);

        qtest_clock_set(to, now);
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        application_time_check(to, gated);
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(dir);
    }
}

static void test_smm_smu_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-smm-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t base = 0xf0060000, b = SMU_SAFE(1);

    /* RESET0 is disabled, but its source is retained alongside RESET1. */
    qtest_writel(from, base + 0x114, 1u << 18);
    qtest_writel(from, base + 0x110, 1);
    qtest_writel(from, base + 0x128, 0x12345678);
    smu_config(from, 1, 10, 3, 6);
    smu_config(from, 1, 10, 4, 14);
    qtest_writel(from, b, 0);
    qtest_writel(from, b, 0x36);
    g_assert_cmphex(qtest_readl(from, base + 0x124), ==, 0x6a);
    g_assert_cmphex(qtest_readl(from, base + 0x104), ==, 0);
    qtest_writel(from, b, 0x46);
    qtest_qmp_eventwait(from, "RESET");
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, base + 0x104), ==, 0x50);
    g_assert_cmphex(qtest_readl(to, base + 0xfc), ==, 0x80);
    g_assert_cmphex(qtest_readl(to, base + 0x124), ==, 0x2286a);
    g_assert_cmphex(qtest_readl(to, base + 0x128), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(to, b + 0x58), ==, 0x040a030a);
    g_assert_cmphex(qtest_readl(to, b + 0x28), ==, 0x20);
    g_assert_cmphex(qtest_readl(to, SMU_GROUP(1, 10) + 0x1c), ==, 0x18);
    g_assert_cmphex(qtest_readl(to, b + 0x20), ==, 1);
    /* A second reset uses the migrated controller configuration. */
    smu_config(to, 1, 10, 7, 14);
    qtest_writel(to, b, 0x76);
    qtest_qmp_eventwait(to, "RESET");
    g_assert_cmphex(qtest_readl(to, base + 0x124), ==, 0x3a86a);
    g_assert_cmphex(qtest_readl(to, b + 0x28), ==, 0x30);
    g_assert_cmphex(qtest_readl(to, SMU_GROUP(1, 10) + 0x1c), ==, 0x80);
    qtest_system_reset(to);
    g_assert_cmphex(qtest_readl(to, base + 0x124), ==, 0);
    g_assert_cmphex(qtest_readl(to, b + 0x28), ==, 0);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_smm_double_reset_migration(void)
{
    const uint64_t smm = 0xf0060000;

    for (unsigned stage = 0; stage < 3; stage++) {
        g_autofree char *dir = g_dir_make_tmp("tc4z-double-reset-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = qtest_init("-machine tc4z "
            "-global tc4z-soc.watchdog-boot-firmware=off");
        QTestState *to = qtest_init("-machine tc4z -incoming defer "
            "-global tc4z-soc.watchdog-boot-firmware=off");

        qtest_writel(from, smm + 0x110, 1);
        qtest_clock_step(from, 1000);
        smm_trigger_application(from, 0, 3);
        if (stage == 1) {
            smm_trigger_application(from, 1, 7);
        } else if (stage == 2) {
            qtest_writel(from, smm + 0x110, 1u << 16);
        }
        qtest_clock_set(to, qtest_clock_step(from, 1));
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        if (stage != 1) {
            smm_trigger_application(to, 1, 7);
        }
        if (stage != 2) {
            g_assert_cmphex(qtest_readl(to, smm + 0xfc) & (1u << 21), ==, 1u << 21);
            smm_check_permanent_cores(to);
        } else {
            g_assert_cmphex(qtest_readl(to, smm + 0xfc) & (1u << 21), ==, 0);
            qtest_writel(to, CPU_PC(3), 0xa0012300);
            qtest_writel(to, CPU_BOOTCON(3), 0);
            g_assert_cmphex(qtest_readl(to, CPU_BOOTCON(3)), ==, 0);
        }
        uint32_t ticks = qtest_readl(to, CPU_BASE(0) + 0x20);
        qtest_clock_step(to, 1000);
        g_assert_cmpuint(qtest_readl(to, CPU_BASE(0) + 0x20), ==, ticks + 50);
        qtest_system_reset(to);
        qtest_writel(to, CPU_PC(3), 0xa0012300);
        qtest_writel(to, CPU_BOOTCON(3), 0);
        g_assert_cmphex(qtest_readl(to, CPU_BOOTCON(3)), ==, 0);
        g_assert_cmphex(qtest_readl(to, smm + 0xfc), ==, 0);
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(dir);
    }
}

static void test_smu_recovery_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-smu-rt-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    uint64_t b = SMU_SAFE(1), a = SMU_GROUP(1, 10);

    smu_rt_setup(from, 1, 0xa01);
    smu_config(from, 1, 10, 18, 14);
    qtest_writel(from, b, 6);
    qtest_clock_set(to, qtest_clock_step(from, 145));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 54);
    g_assert_cmphex(qtest_readl(to, a + 0x18), ==, 1);
    g_assert_cmphex(qtest_readl(to, b + 4) & 0x10000, ==, 0x10000);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, a + 0x18), ==, 0x40001);
    g_assert_cmphex(qtest_readl(to, a + 0x1c), ==, 0x40001);
    g_assert_cmphex(qtest_readl(to, b + 0x58), ==, 0x120a0000);
    g_assert_cmphex(qtest_readl(to, b + 0x28), ==, 0x10);

    /* A timeout generated while fSPB is stopped remains pending over migration. */
    smu_config(to, 1, 10, 18, 2);
    qtest_writel(to, b, 5);
    qtest_writel(to, a + 0x18, UINT32_MAX);
    qtest_writel(to, b, 6);
    qtest_writel(to, 0xf0064200, (1u << 19) | 100);
    qtest_writel(to, 0xf0064400, 0x10002);
    qtest_writel(to, 0xf0064200, 100);
    qtest_clock_step(to, 200);
    g_assert_cmphex(qtest_readl(to, a + 0x18), ==, 1);
    {
        g_autofree char *pending_path = g_build_filename(directory, "pending.sock", NULL);
        g_autofree char *pending_uri = g_strdup_printf("unix:%s", pending_path);
        QTestState *restored = qtest_init("-machine tc4z -incoming defer");

        qtest_clock_set(restored, qtest_clock_step(to, 1));
        qtest_qmp_assert_success(restored,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", pending_uri);
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", pending_uri);
        tc4z_wait_migration(to);
        tc4z_wait_migration(restored);
        g_assert_cmphex(qtest_readl(restored, a + 0x18), ==, 1);
        g_assert_false(qtest_readl(restored, SMU_SRC(3)) & (1u << 24));
        qtest_writel(restored, 0xf0064200, (1u << 19) | 100);
        g_assert_cmphex(qtest_readl(restored, a + 0x18), ==, 0x40001);
        g_assert_true(qtest_readl(restored, SMU_SRC(3)) & (1u << 24));
        g_assert_cmphex(qtest_readl(restored, b + 0x28), ==, 0x20);
        qtest_writel(restored, SMU_SRC(3), 1u << 25); /* CLRR */
        qtest_clock_step(restored, 100);
        g_assert_false(qtest_readl(restored, SMU_SRC(3)) & (1u << 24));
        qtest_quit(restored);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_smu_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-smu-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    uint64_t b = SMU_SAFE(0), a = SMU_GROUP(0, 8);

    wtu_config(from, 0, 0xfffc0001);
    wtu_config(from, 7, 0xfffc0001);
    qtest_writel(from, b, 0);
    qtest_writel(from, WTU_CTRLA(2), 0); /* WTU level and pending AEM */
    qtest_writel(from, 0xf00240f4, 0x10); /* NMI already handled */
    qtest_writel(from, SMU_SAFE(1), 0);
    smu_config(from, 1, 16, 31, 13);
    qtest_writel(from, SMU_SAFE(1) + 0x1c, 0xffbc);
    qtest_clock_set(to, qtest_clock_step(from, 15));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, 0xf002411c), ==, 0); /* No replay */
    g_assert_cmphex(qtest_readl(to, a + 0x18), ==, 0x84); /* CPU2 + aggregate */
    g_assert_cmphex(qtest_readl(to, b + 0x50), ==, 0x200);
    g_assert_cmphex(qtest_readl(to, b + 0x28), ==, 0x10);
    g_assert_cmphex(qtest_readl(to, SMU_SAFE(1) + 0x1c), ==, 0xffbc);
    qtest_clock_step(to, 4);
    g_assert_cmphex(qtest_readl(to, b + 0x50), ==, 0x200);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, b + 0x50), ==, 0x02000200);
    qtest_writel(to, b, 5);
    qtest_writel(to, a + 0x18, 4);
    g_assert_cmphex(qtest_readl(to, a + 0x18), ==, 0x84); /* Active source */
    wtu_config(to, 2, 0xfffc0001);
    qtest_writel(to, b, 5);
    qtest_writel(to, a + 0x18, 0x84);
    qtest_writel(to, b + 0x54, UINT32_MAX);
    qtest_writel(to, WTU_CTRLA(2), 0);
    g_assert_cmphex(qtest_readl(to, 0xf002411c), ==, 0x10);
    qtest_set_irq_in(to, "/machine/soc/smu", "sf", 543, 1);
    g_assert_cmphex(qtest_readl(to, 0xf002411c), ==, 0x90);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_scu_trap_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-scu-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t b = 0xf00240e8;

    qtest_writel(from, b + 0x38, 0x3e7);
    qtest_writel(from, b + 0x10, 0x10);
    qtest_set_irq_in(from, "/machine/soc/scu-trap", "trap", 4, 1);
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, b + 0x34), ==, 0x10);
    g_assert_cmphex(qtest_readl(to, b + 0x38), ==, 0x3e7);
    qtest_writel(to, b + 0x18, 0x10);
    g_assert_cmphex(qtest_readl(to, b + 0x34), ==, 0);
    qtest_set_irq_in(to, "/machine/soc/scu-trap", "trap", 4, 1);
    g_assert_cmphex(qtest_readl(to, b + 0x34), ==, 0); /* Same high is no new event */
    qtest_set_irq_in(to, "/machine/soc/scu-trap", "trap", 4, 0);
    qtest_set_irq_in(to, "/machine/soc/scu-trap", "trap", 4, 1);
    g_assert_cmphex(qtest_readl(to, b + 0x34), ==, 0x10);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_wtu_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-wtu-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    uint64_t a = WTU_CTRLA(1);

    wtu_config(from, 1, 0xfffe0020);
    qtest_writel(from, WTU_CTRLA(5), 0xf8); /* Migrate an open shadow update */
    qtest_writel(from, WTU_CTRLA(5) + 4, 0x24680021);
    qtest_writel(from, 0xf0029500, 0); /* SAFE1 SSM0 RUN */
    qtest_clock_set(to, qtest_clock_step(from, 1937));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, a + 8), ==, 0xffff0020);
    qtest_clock_step(to, 622);
    g_assert_cmphex(qtest_readl(to, a + 8), ==, 0xffff0020);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, a + 8), ==, 0xfffe0024);
    g_assert_cmphex(qtest_readl(to, WTU_CTRLA(5)) & 1, ==, 0);
    qtest_writel(to, WTU_CTRLA(5), 1);
    g_assert_cmphex(qtest_readl(to, WTU_CTRLA(5) + 8), ==, 0x24680021);
    qtest_writel(to, WTU_CTRLA(5) - 4, 4); /* Select migrated SMU RUN input */
    wtu_config(to, 5, 0x24680061);
    qtest_writel(to, WTU_CTRLA(5), 0xf8);
    g_assert_cmphex(qtest_readl(to, WTU_CTRLA(5)) & 1, ==, 0);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_tps_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-tps-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    uint64_t base = CPU_BASE(2) + 0x1e400;

    qtest_writel(from, base + 4, 10);
    qtest_writel(from, base + 8, 100);
    qtest_writel(from, base + 12, 200);
    qtest_clock_set(to, qtest_clock_step(from, 155));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, base), ==, 0x20001);
    g_assert_cmpuint(qtest_readl(to, base + 8), ==, 85);
    g_assert_cmpuint(qtest_readl(to, base + 12), ==, 185);
    qtest_clock_step(to, 5);
    g_assert_cmpuint(qtest_readl(to, base + 8), ==, 84);
    qtest_clock_step(to, 840);
    g_assert_cmphex(qtest_readl(to, base), ==, 0x20003);
    g_assert_cmpuint(qtest_readl(to, base + 8), ==, 0);
    g_assert_cmpuint(qtest_readl(to, base + 12), ==, 100);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_dma_double_buffer_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-dma-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t dma0 = 0xF4410000, dma1 = 0xF4414000;
    const uint64_t ch0 = dma0 + 0x2000, ch1 = dma1 + 0x2000;

    qtest_writel(from, dma0, 0);
    qtest_writel(from, dma1, 0);
    qtest_writel(from, 0xB0400800, 0x55aa1122);
    qtest_writel(from, 0xB0400804, 0x66bb3344);
    dma_test_config(from, dma1, 0, 1 | (2U << 21), 0x080a0088);
    qtest_writel(from, ch1 + 8, 0xB0400800);
    qtest_writel(from, ch1 + 0xc, 0xB0480800);
    qtest_writel(from, ch1 + 0x18, 0xB0480900);
    qtest_writel(from, ch1 + 0x1c, 1U << 31);
    qtest_clock_step(from, 1000);
    g_assert_cmphex(qtest_readl(from, dma1 + 0x1048), ==, 1U << 27);
    qtest_writel(from, 0xB0400100, 0x11223344);
    qtest_writel(from, 0xB0400104, 0x55667788);
    dma_test_config(from, dma0, 0, 2 | (2U << 21) | (1U << 19), 0x080b0088);
    qtest_writel(from, ch0 + 0x18, 0xB0480300);
    qtest_writel(from, ch0 + 0x1c, 1U << 31);
    qtest_writel(from, ch0 + 0x1c, 1U << 24);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);

    g_assert_cmphex(qtest_readl(to, ch0 + 0x1c), ==, 2);
    qtest_clock_step_next(to);
    g_assert_cmphex(qtest_readl(to, ch0 + 0x1c), ==, 0xc00002);
    g_assert_cmphex(qtest_readl(to, 0xB0480100), ==, 0x11223344);
    g_assert_cmphex(qtest_readl(to, ch0 + 0x18), ==, 0xB0480300);
    qtest_clock_step(to, 1000);
    g_assert_cmphex(qtest_readl(to, 0xB0480104), ==, 0);
    qtest_writel(to, ch0 + 0x1c, (1U << 31) | (1U << 23));
    qtest_clock_step(to, 1000);
    g_assert_cmphex(qtest_readl(to, 0xB0480300), ==, 0x55667788);

    /* Exhausted buffer state must reject a request until software switches. */
    qtest_writel(to, ch1 + 0x1c, 1U << 31);
    qtest_clock_step(to, 1000);
    g_assert_cmphex(qtest_readl(to, ch1 + 0x1c) & 0x3fff, ==, 0);
    g_assert_cmphex(qtest_readl(to, 0xB0480804), ==, 0);
    qtest_writel(to, ch1 + 0x1c, (1U << 24) | (1U << 26));
    qtest_writel(to, ch1 + 0x1c, (1U << 31) | (1U << 23));
    qtest_clock_step(to, 1000);
    g_assert_cmphex(qtest_readl(to, 0xB0480900), ==, 0x66bb3344);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_qspi_egtm_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-egtm-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t base = 0xF4401000, tom = 0xF90813c0;

    qspi_test_clock(from);
    egtm_setup(from);
    qspi_egtm_setup(from, 0, 15, 4);
    qtest_clock_step(from, 11000);
    g_assert_cmphex(qspi_bus_read(from, base + 0x180, 4), ==, 0x55);
    g_assert_cmphex(qtest_readl(from, tom + 0x18), ==, 1);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, base + 0x140) >> 28, ==, 0);
    g_assert_cmphex(qtest_readl(to, tom + 0x18), ==, 1);
    qtest_clock_step(to, 1499);
    g_assert_cmphex(qtest_readl(to, tom + 0x18), ==, 0);
    g_assert_cmphex(qtest_readl(to, base + 0x140) & 0xf00000, ==, 0);
    qtest_clock_step(to, 8500);
    g_assert_cmphex(qspi_bus_read(to, base + 0x180, 4), ==, 0xaa);
    g_assert_cmphex(qtest_readl(to, base + 0x140) & 0x1ff, ==, 0);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_migration_pending_io(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t qspi = 0xF4401000, dma = 0xF4410000;
    const uint64_t src = 0xF4432000 + 280 * 4;
    const uint64_t rxsrc = 0xF4432000 + 281 * 4;
    const uint64_t lwsr = 0xF4430C00 + 7 * 0x34;
    const uint64_t errsrc = 0xF4432000 + 282 * 4;
    const uint32_t config = (1U << 23) | (7U << 12) | 2;
    uint32_t pending, winner, clock, rxpending, errpending, stmclock;

    stmclock = qtest_readl(from, 0xF0064410);
    qtest_writel(from, dma, 0);
    qtest_writel(from, dma + 0x4000, 0);
    qtest_writel(from, dma + 0x80, 0xabcdef01);
    qtest_writel(from, dma + 0x4080, 0x12345678);
    qtest_clock_step(from, 7);
    /* Migrate a stopped counter with a partial 20 ns tick on each DMA. */
    qtest_writel(from, 0xF0064410, stmclock & ~0x1f000000U);

    qspi_test_clock(from);
    qtest_writel(from, qspi, 0);
    qtest_writel(from, qspi + 0x114, 0x402);
    qtest_writel(from, rxsrc, (1U << 23) | 33);
    qtest_writel(from, errsrc, (1U << 23) | 34);
    qtest_writel(from, qspi + 0x140, 2);
    qtest_writel(from, errsrc, (1U << 23) | 34 | (1U << 25));
    errpending = qtest_readl(from, errsrc);
    g_assert_false(errpending & (1U << 24));
    qtest_writel(from, qspi + 0x110, 0x21004000);
    qtest_writel(from, qspi + 0x154, 39);
    qtest_writel(from, qspi + 0x15c, 1 | (1U << 22));
    qtest_writel(from, qspi + 0x160, 0x11223344);
    qtest_clock_step_next(from);
    g_assert_cmphex(qspi_bus_read(from, qspi + 0x180, 4), ==, 0x11223344);
    qtest_writel(from, qspi + 0x160, 0x55667788);

    qtest_writel(from, dma, 0);
    dma_test_config(from, dma, 2, 1 | (2U << 21), 0x08000088);
    qtest_writel(from, 0xB0400100, 0xAABBCCDD);
    qtest_writel(from, dma + 0x1e08, 1U << 16);
    qtest_writel(from, src, config | (1U << 26));
    pending = qtest_readl(from, src);
    rxpending = qtest_readl(from, rxsrc);
    g_assert_false(rxpending & (1U << 27));
    winner = qtest_readl(from, lwsr);
    clock = qtest_readl(from, 0xF0064420);
    qtest_writel(from, CPU_BASE(3) + 0x1c000, 0xB0401000);
    qtest_writel(from, CPU_BASE(3) + 0x1c004, 0xB0401080);
    qtest_writel(from, CPU_BASE(3) + 0x1e01c, 1);
    qtest_writel(from, CPU_BASE(3) + 0x1fe34, 7);
    qtest_writel(from, CPU_BASE(3) + 0x1fe14, 0x12);

    /* A second QSPI has parsed one of the two data words, while paused. */
    qtest_writel(from, qspi + 0x200, 0);
    qtest_writel(from, qspi + 0x310, 0x20004000);
    qtest_writel(from, qspi + 0x358, (4U << 23) | (1U << 22) | 1);
    qtest_writel(from, qspi + 0x358, 0x12345678);
    qtest_writel(from, qspi + 0x400, 0);
    qtest_writel(from, qspi + 0x510, 0x21004000);
    qtest_writel(from, qspi + 0x5b4, 3);
    qtest_writel(from, qspi + 0x5b8, 0x80110000);
    qtest_writel(from, qspi + 0x55c, (7U << 23) | 1);
    qtest_writel(from, qspi + 0x560, 0x66);
    qtest_writel(from, qspi + 0x600, 0);
    qtest_set_irq_in(from, "/machine/soc/qspi3", "trigger", 0, 1);
    qtest_writel(from, qspi + 0x710, 0x31004000);
    qtest_writel(from, qspi + 0x75c, (7U << 23) | 1);
    qtest_writel(from, qspi + 0x760, 0x99);

    /* Error status survives migration without replaying an acknowledged IRQ. */
    dma_test_config(from, dma + 0x4000, 3, 1, 0x08030088);
    qtest_writel(from, dma + 0x607c, 1U << 31);
    g_assert_cmphex(qtest_readl(from, dma + 0x5048), ==, 0x80003);
    qtest_writel(from, 0xF4432930, (1U << 25) | (1U << 28));

    /* qtest's clock is process-local: align it before loading timer epochs. */
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, dma + 0x5048), ==, 0x80003);
    g_assert_false(qtest_readl(to, 0xF4432930) & (1U << 24));
    qtest_writel(to, dma + 0x607c, 1U << 31);
    g_assert_cmphex(qtest_readl(to, dma + 0x5048), ==, 0xc0003);
    g_assert_true(qtest_readl(to, 0xF4432930) & (1U << 24));
    g_assert_cmphex(qtest_readl(to, src), ==, pending);
    g_assert_cmphex(qtest_readl(to, rxsrc), ==, rxpending);
    g_assert_cmphex(qtest_readl(to, errsrc), ==, errpending);
    g_assert_cmphex(qtest_readl(to, lwsr), ==, winner);
    g_assert_cmphex(qtest_readl(to, 0xF0064420), ==, clock);
    g_assert_cmphex(qtest_readl(to, CPU_BASE(3) + 0x1c000), ==, 0xB0401000);
    g_assert_cmphex(qtest_readl(to, CPU_BASE(3) + 0x1c004), ==, 0xB0401080);
    g_assert_cmphex(qtest_readl(to, CPU_BASE(3) + 0x1e01c), ==, 1);
    g_assert_cmphex(qtest_readl(to, CPU_BASE(3) + 0x1fe34), ==, 7);
    g_assert_cmphex(qtest_readl(to, CPU_BASE(3) + 0x1fe14), ==, 0x12);
    g_assert_cmphex(qtest_readl(to, qspi + 0x154), ==, (35U << 16) | 39);
    /* Resume pending work, allowing unrelated periodic timer events. */
    qspi_wait_rx(to, qspi, 1);
    g_assert_cmphex(qtest_readl(to, 0xB0480100), ==, 0xAABBCCDD);
    g_assert_false(qtest_readl(to, src) & (1U << 24));
    g_assert_cmphex(qspi_bus_read(to, qspi + 0x180, 4), ==, 0x55667788);
    g_assert_true(qtest_readl(to, rxsrc) & (1U << 27));
    g_assert_cmphex(qtest_readl(to, qspi + 0x154), ==, (31U << 16) | 39);
    g_assert_cmphex(qtest_readl(to, dma + 0x80), ==, 0xabcdef01);
    g_assert_cmphex(qtest_readl(to, dma + 0x4080), ==, 0x12345678);
    qtest_writel(to, 0xF0064410, stmclock);
    qtest_clock_step(to, 13);
    g_assert_cmphex(qtest_readl(to, dma + 0x80), ==, 0xabcdef02);
    g_assert_cmphex(qtest_readl(to, dma + 0x4080), ==, 0x12345679);
    qtest_writel(to, qspi + 0x358, (7U << 23) | 1);
    qtest_writel(to, qspi + 0x310, 0x21004000);
    qspi_wait_rx(to, qspi + 0x200, 2);
    g_assert_cmphex(qspi_bus_read(to, qspi + 0x380, 4), ==, 0x12345678);
    g_assert_cmphex(qspi_bus_read(to, qspi + 0x380, 4), ==, 1);
    g_assert_cmphex(qtest_readl(to, qspi + 0x340) & 0x1ff, ==, 0);
    g_assert_cmphex(qtest_readl(to, qspi + 0x5b4), ==, 0x20003);
    g_assert_cmphex(qspi_bus_read(to, qspi + 0x580, 4), ==, 0x66);
    qtest_writel(to, qspi + 0x560, 0x77);
    qspi_wait_rx(to, qspi + 0x400, 1);
    g_assert_cmphex(qtest_readl(to, qspi + 0x5b4), ==, 0x10003);
    g_assert_cmphex(qtest_readl(to, qspi + 0x5b8) & 0x220000, ==, 0x20000);
    qtest_writel(to, qspi + 0x560, 0x88);
    qspi_wait_rx(to, qspi + 0x400, 2);
    g_assert_cmphex(qtest_readl(to, qspi + 0x5b4), ==, 3);
    g_assert_cmphex(qtest_readl(to, qspi + 0x5b8) & 0x220000, ==, 0x220000);
    qtest_set_irq_in(to, "/machine/soc/qspi3", "trigger", 0, 1);
    g_assert_cmphex(qtest_readl(to, qspi + 0x740) >> 28, ==, 0);
    qtest_set_irq_in(to, "/machine/soc/qspi3", "trigger", 0, 0);
    qtest_set_irq_in(to, "/machine/soc/qspi3", "trigger", 0, 1);
    qspi_wait_rx(to, qspi + 0x600, 1);
    g_assert_cmphex(qspi_bus_read(to, qspi + 0x780, 4), ==, 0x99);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_qspi_dma_xxl(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t qspi = 0xF4401000, dma = 0xF4410000;
    const uint64_t rxch = dma + 0x2000, txch = rxch + 0x20;
    const uint64_t txsrc = 0xF4432000 + 280 * 4;
    uint8_t input[40], output[40];

    for (unsigned i = 0; i < sizeof(input); i++) {
        input[i] = i * 3 + 1;
    }
    qtest_memwrite(s, 0xB0400100, input, sizeof(input));
    qspi_test_clock(s);
    /* Authorize the DMA data master in QSPI APU-P. */
    qtest_writel(s, qspi + 0x40, 0x10010003);
    qtest_writel(s, dma, 0);
    dma_test_config(s, dma, 0, 10 | (2U << 21), 0x08100088);
    dma_test_config(s, dma, 1, 10 | (2U << 21), 0x08200088);
    qtest_writel(s, rxch + 8, qspi + 0x180);
    qtest_writel(s, txch + 0xc, qspi + 0x160);
    qtest_writel(s, dma + 0x1e00, 1U << 16);
    qtest_writel(s, dma + 0x1e04, 1U << 16);
    qtest_writel(s, txsrc, (1U << 23) | (7U << 12) | 1);
    qtest_writel(s, txsrc + 4, (1U << 23) | (7U << 12));
    qtest_writel(s, qspi, 0);
    qtest_writel(s, qspi + 0x114, 0x50000600);
    qtest_writel(s, qspi + 0x154, 39);
    qtest_writel(s, qspi + 0x15c, 1 | (1U << 22));
    qtest_writel(s, qspi + 0x110, 0x21004000);
    /* Start the refill chain in RUN, after pre-filling BACON in PAUSE. */
    qtest_writel(s, qspi + 0x140, 0x200);
    for (unsigned i = 0; i < 100; i++) {
        qtest_clock_step(s, 10000);
    }
    qtest_memread(s, 0xB0480100, output, sizeof(output));
    g_assert_cmpmem(output, sizeof(output), input, sizeof(input));
    g_assert_cmphex(qtest_readl(s, qspi + 0x154), ==, 39);
    g_assert_cmphex(qtest_readl(s, qspi + 0x140) & 0xf0ff01ff, ==, 0);
    g_assert_cmphex(qtest_readl(s, rxch + 0x1c) & 0x3fff, ==, 0);
    g_assert_cmphex(qtest_readl(s, txch + 0x1c) & 0x3fff, ==, 0);
    qtest_quit(s);
}

static void test_tmadc_startup(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t adc = 0xF5000000, tm = 0xF5020000;
    for (unsigned n = 0; n < 5; n++) {
        g_assert_cmphex(qtest_readb(s, tm + n * 0x800 + 0x1d4), ==, 1);
    }
    qtest_writel(s, adc + 0x890, 0x1f);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, tm + 0x1d4), ==, 1);
    qtest_writel(s, adc, 0);
    qtest_clock_step(s, 1000);
    for (unsigned n = 0; n < 5; n++) {
        uint64_t base = tm + n * 0x800;
        g_assert_cmphex(qtest_readl(s, base + 0x1d4), ==, 0);
        qtest_writel(s, base + 0x10, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0x10), ==, 0xffff);
        qtest_writel(s, base + 0x1c, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0x1c), ==, 0x1ffffff);
        qtest_writeb(s, base, 3);
        g_assert_cmphex(qtest_readl(s, base), ==, 2);
        g_assert_cmphex(qtest_readl(s, base + 0x1d4), ==, 0x12);
    }
    qtest_clock_step(s, 10000);
    for (unsigned n = 0; n < 5; n++) {
        g_assert_cmphex(qtest_readl(s, tm + n * 0x800 + 0x1d4), ==, 0x26);
    }
    qtest_writel(s, adc, 1);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, tm + 0x1d4), ==, 0x26);
    qtest_writel(s, adc, 0);
    qtest_clock_step(s, 1000000);
    for (unsigned n = 0; n < 5; n++) {
        uint64_t base = tm + n * 0x800;
        g_assert_cmphex(qtest_readl(s, base + 0x1d4), ==, 0x2a);
        qtest_writel(s, base + 0x1d4, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, base + 0x1d4), ==, 0x2a);
        qtest_writel(s, base, 0); /* RUN=0 is no action. */
        g_assert_cmphex(qtest_readl(s, base) & 2, ==, 2);
        qtest_writel(s, base + 0xc, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x194), ==, 0);
    }
    /* Disabling one kernel cancels its analog state, not adjacent kernels. */
    qtest_writel(s, adc + 0x890, 0xf);
    g_assert_cmphex(qtest_readl(s, tm + 0x21d4), ==, 1);
    g_assert_cmphex(qtest_readl(s, tm + 0x2000) & 2, ==, 0);
    g_assert_cmphex(qtest_readl(s, tm + 0x1d4), ==, 0x2a);
    qtest_writel(s, adc + 0x890, 0x1f);
    qtest_clock_step(s, 1000);
    qtest_writel(s, tm + 0x2000, 2); /* RUN without a calibration request. */
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, tm + 0x21d4), ==, 0x22);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, adc + 0x890), ==, 0);
    g_assert_cmphex(qtest_readl(s, tm + 0x21d4), ==, 1);
    qtest_quit(s);
}

static void nvmr_test_write(QTestState *s, uint64_t ctrl, uint32_t address,
                           uint32_t low, uint32_t high)
{
    qtest_writel(s, ctrl + 0x7c, 0x2ff);
    qtest_writel(s, ctrl + 0x74, 1);
    qtest_writel(s, ctrl + 0x3c, address);
    qtest_writel(s, ctrl + 0x40, low);
    qtest_writel(s, ctrl + 0x44, high);
    qtest_writel(s, ctrl + 0x74, 2);
}

static void test_nvmr_eeprom_write(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    for (unsigned bank = 0; bank < 2; bank++) {
        uint64_t ctrl = bank ? 0xF80C0000 : 0xF8080000;
        uint32_t end = bank ? 0xAE820000 : 0xAE100000;
        uint32_t address = end - 8;
        nvmr_test_write(s, ctrl, address, 0xc0000f5d, 0x000f8007);
        g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 1);
        qtest_clock_step(s, 4999);
        g_assert_cmphex(qtest_readl(s, address), ==, UINT32_MAX);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 2);
        g_assert_cmphex(qtest_readl(s, address), ==, 0xc0000f5d);
        g_assert_cmphex(qtest_readl(s, address + 4), ==, 0x000f8007);
        g_assert_cmphex(qtest_readl(s, address - 4), ==, UINT32_MAX);
        /* RRAM supports overwriting zeros with ones without an erase command. */
        nvmr_test_write(s, ctrl, address, UINT32_MAX, 0xa55aa55a);
        qtest_clock_step(s, 5000);
        g_assert_cmphex(qtest_readl(s, address), ==, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, address + 4), ==, 0xa55aa55a);
        qtest_system_reset(s);
        g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 0);
        g_assert_cmphex(qtest_readl(s, address + 4), ==, 0xa55aa55a);
        /* Reset cancels an in-flight page, retaining the prior contents. */
        nvmr_test_write(s, ctrl, address, 0, 0);
        qtest_system_reset(s);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, address + 4), ==, 0xa55aa55a);
        /* Data/address/request writes during BUSY cannot alter the page. */
        nvmr_test_write(s, ctrl, address, 0x12345678, 0x11223344);
        qtest_writel(s, ctrl + 0x40, 0);
        qtest_writel(s, ctrl + 0x3c, address - 8);
        qtest_writel(s, ctrl + 0x74, 1);
        g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 9);
        qtest_clock_step(s, 5000);
        g_assert_cmphex(qtest_readl(s, address), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, address + 4), ==, 0x11223344);
        g_assert_cmphex(qtest_readl(s, address - 8), ==, UINT32_MAX);
    }
    qtest_quit(s);
}

#ifndef _WIN32
static char *nvmr_file_args(const char *path0, const char *path1)
{
    g_autofree char *q0 = g_shell_quote(path0);
    g_autofree char *q1 = g_shell_quote(path1);

    return g_strdup_printf("-machine tc4z "
        "-object memory-backend-file,id=nv0,size=1048576,mem-path=%s,share=on "
        "-object memory-backend-file,id=nv1,size=131072,mem-path=%s,share=on "
        "-global tc4z-soc.dmur0-memdev=nv0 -global tc4z-soc.dmur1-memdev=nv1",
        q0, q1);
}

static void test_nvmr_eeprom_persistence(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-dmur-files-XXXXXX", NULL);
    g_autofree char *path0 = g_build_filename(directory, "dmur0.bin", NULL);
    g_autofree char *path1 = g_build_filename(directory, "dmur1.bin", NULL);
    g_autofree char *args = nvmr_file_args(path0, path1);
    const char *paths[] = { path0, path1 };
    const size_t sizes[] = { 1048576, 131072 };
    uint8_t *expected[2];

    for (unsigned bank = 0; bank < 2; bank++) {
        expected[bank] = g_malloc(sizes[bank]);
        memset(expected[bank], 0xff, sizes[bank]);
        stl_le_p(expected[bank] + 0x40, 0x12345678 + bank);
        g_assert_true(g_file_set_contents(paths[bank], (char *)expected[bank],
                                          sizes[bank], NULL));
    }
    for (unsigned boot = 0; boot < 3; boot++) {
        QTestState *s = qtest_init(args);

        qobject_unref(qtest_qmp_assert_failure_ref(s,
            "{ 'execute': 'object-del', 'arguments': { 'id': 'nv0' } }"));
        for (unsigned bank = 0; bank < 2; bank++) {
            uint64_t ctrl = bank ? 0xf80c0000 : 0xf8080000;
            uint32_t base = bank ? 0xae800000 : 0xae000000;
            uint32_t end = base + sizes[bank];

            g_assert_cmphex(qtest_readl(s, base + 0x40), ==, 0x12345678 + bank);
            g_assert_cmphex(qtest_readl(s, end - 16), ==,
                            (uint32_t)ldl_le_p(expected[bank] + sizes[bank] - 16));
            g_assert_cmphex(qtest_readl(s, end - 8), ==, UINT32_MAX);
            if (boot < 2) {
                uint32_t lo = boot ? 0xfedcba98 : 0x10203040;
                uint32_t hi = 0xa55aa55a + bank;

                nvmr_test_write(s, ctrl, end - 16, lo, hi);
                qtest_clock_step(s, 4999);
                g_assert_cmphex(qtest_readl(s, end - 16), ==,
                                (uint32_t)ldl_le_p(expected[bank] + sizes[bank] - 16));
                qtest_clock_step(s, 1);
                g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 2);
                stl_le_p(expected[bank] + sizes[bank] - 16, lo);
                stl_le_p(expected[bank] + sizes[bank] - 12, hi);
            }
        }
        /* Unfinished writes must not leak to disk on reset or process exit. */
        for (unsigned bank = 0; bank < 2; bank++) {
            nvmr_test_write(s, bank ? 0xf80c0000 : 0xf8080000,
                            bank ? 0xae81fff8 : 0xae0ffff8, 0, 0);
        }
        if (boot == 1) {
            qtest_system_reset(s);
            qtest_clock_step(s, 10000);
        }
        qtest_quit(s);
        for (unsigned bank = 0; bank < 2; bank++) {
            g_autofree char *actual = NULL;
            gsize length;

            g_assert_true(g_file_get_contents(paths[bank], &actual, &length, NULL));
            g_assert_cmpmem(actual, length, expected[bank], sizes[bank]);
        }
    }
    for (unsigned bank = 0; bank < 2; bank++) {
        g_free(expected[bank]);
        g_unlink(paths[bank]);
    }
    g_rmdir(directory);
}

static void test_nvmr_memdev_validation(void)
{
    if (!g_test_subprocess()) {
        g_test_trap_subprocess(NULL, 15 * G_USEC_PER_SEC, 0);
        g_test_trap_assert_passed();
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-dmur-invalid-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "readonly.bin", NULL);
    g_autofree char *data = g_malloc0(131072);
    g_autofree char *readonly = g_strdup_printf(
        "memory-backend-file,id=nv,size=131072,mem-path=%s,readonly=on,share=on", path);
    const char *backends[] = {
        "memory-backend-ram,id=nv,size=4096", readonly,
        "memory-backend-ram,id=nv,size=1048576",
    };
    const char *props[] = {
        "tc4z-soc.dmur0-memdev=nv", "tc4z-soc.dmur1-memdev=nv",
        "tc4dx-soc.dmur0-memdev=nv",
    };
    const char *errors[] = {
        "dmur0-memdev must have size 1048576 bytes",
        "dmur1-memdev must provide writable RAM",
        "dmur0-memdev requires a TC4Z SoC",
    };

    g_assert_true(g_file_set_contents(path, data, 131072, NULL));
    for (unsigned n = 0; n < ARRAY_SIZE(backends); n++) {
        const char *argv[] = {
            qtest_qemu_binary(NULL), "-machine", n == 2 ? "KIT_A3G_TC4D7_LITE" : "tc4z",
            "-display", "none", "-audio", "none", "-accel", "qtest", "-S",
            "-run-with", "exit-with-parent=on", "-object", backends[n],
            "-global", props[n], NULL,
        };
        g_autofree char *error_output = NULL;
        GError *error = NULL;
        int status;

        g_assert_true(g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_DEFAULT,
                                   NULL, NULL, NULL, &error_output, &status, &error));
        g_assert_no_error(error);
        g_assert_true(WIFEXITED(status));
        g_assert_cmpint(WEXITSTATUS(status), ==, 1);
        g_assert_nonnull(strstr(error_output, errors[n]));
    }
    g_unlink(path);
    g_rmdir(directory);
}

static void test_nvmr_file_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-dmur-migrate-XXXXXX", NULL);
    g_autofree char *socket = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", socket);
    char *paths[4];
    QTestState *guests[2];

    for (unsigned guest = 0; guest < 2; guest++) {
        for (unsigned bank = 0; bank < 2; bank++) {
            g_autofree char *name = g_strdup_printf("guest%u-bank%u.bin", guest, bank);
            size_t size = bank ? 131072 : 1048576;
            g_autofree char *data = g_malloc(size);

            paths[guest * 2 + bank] = g_build_filename(directory, name, NULL);
            memset(data, guest ? 0x5a : 0xff, size);
            g_assert_true(g_file_set_contents(paths[guest * 2 + bank], data,
                                              size, NULL));
        }
        g_autofree char *args = nvmr_file_args(paths[guest * 2], paths[guest * 2 + 1]);
        guests[guest] = qtest_initf("%s %s", args, guest ? "-incoming defer" : "");
    }
    nvmr_test_write(guests[0], 0xf8080000, 0xae0ffff8, 0x12345678, 0x87654321);
    qtest_clock_step(guests[0], 5000);
    nvmr_test_write(guests[0], 0xf80c0000, 0xae81fff8, 0x11223344, 0xaabbccdd);
    qtest_clock_set(guests[1], qtest_clock_step(guests[0], 2500));
    qtest_qmp_assert_success(guests[1],
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(guests[0],
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(guests[0]);
    tc4z_wait_migration(guests[1]);
    g_assert_cmphex(qtest_readl(guests[1], 0xae000000), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(guests[1], 0xae0ffff8), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(guests[1], 0xae81fff8), ==, UINT32_MAX);
    qtest_clock_step(guests[1], 2499);
    g_assert_cmphex(qtest_readl(guests[1], 0xae81fff8), ==, UINT32_MAX);
    qtest_clock_step(guests[1], 1);
    g_assert_cmphex(qtest_readl(guests[1], 0xae81fff8), ==, 0x11223344);
    g_assert_cmphex(qtest_readl(guests[1], 0xf80c0078), ==, 2);
    qtest_quit(guests[0]);
    qtest_quit(guests[1]);
    g_autofree char *args = nvmr_file_args(paths[2], paths[3]);
    QTestState *restarted = qtest_init(args);
    g_assert_cmphex(qtest_readl(restarted, 0xae0ffffc), ==, 0x87654321);
    g_assert_cmphex(qtest_readl(restarted, 0xae81fffc), ==, 0xaabbccdd);
    qtest_quit(restarted);
    for (unsigned i = 0; i < ARRAY_SIZE(paths); i++) {
        g_unlink(paths[i]);
        g_free(paths[i]);
    }
    g_rmdir(directory);
}
#endif

static void test_nvmr_eeprom_errors(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t ctrl = 0xF8080000;
    const uint32_t invalid[] = {0xAE000001, 0xAE100000, 0xAE400000,
                                0xAE800000, 0x70000000};
    for (unsigned i = 0; i < ARRAY_SIZE(invalid); i++) {
        nvmr_test_write(s, ctrl, invalid[i], 0, 0);
        g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 0x108);
        qtest_clock_step(s, 5000);
        g_assert_cmphex(qtest_readl(s, 0xAE000000), ==, UINT32_MAX);
    }
    nvmr_test_write(s, 0xF80C0000, 0xAE820000, 0, 0);
    g_assert_cmphex(qtest_readl(s, 0xF80C0078), ==, 0x108);
    g_assert_cmphex(qtest_readl(s, 0xAE800000), ==, UINT32_MAX);
    qtest_writel(s, ctrl + 0x7c, 0x2ff);
    qtest_writel(s, ctrl + 0x74, 1);
    qtest_writel(s, ctrl + 0x3c, 0xAE000000);
    qtest_writel(s, ctrl + 0x40, 0);
    qtest_writel(s, ctrl + 0x74, 2); /* Only half the page was supplied. */
    g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 8);
    qtest_clock_step(s, 5000);
    g_assert_cmphex(qtest_readl(s, 0xAE000000), ==, UINT32_MAX);
    qtest_system_reset(s);
    qtest_writel(s, ctrl + 0x40, 0);
    qtest_writel(s, ctrl + 0x44, 0);
    qtest_writel(s, ctrl + 0x74, 2); /* INITWR was not requested. */
    g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 8);
    qtest_writel(s, ctrl + 0x74, 4); /* Margin reads remain unsupported. */
    g_assert_cmphex(qtest_readl(s, ctrl + 0x78), ==, 8);
    qtest_quit(s);
}

static void test_sent_control_time(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    for (unsigned i = 0; i < 2; i++) {
        uint64_t base = 0xF4403000ULL + i * 0x1000;
        uint64_t last = base + 0x480;
        g_assert_cmphex(qtest_readl(s, base), ==, 3);
        qtest_writel(s, base + 0x18, 0x80120009);
        g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0x120001);
        qtest_writel(s, last + 4, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, last + 4), ==, 0xffff);
        qtest_writel(s, last + 8, 1);
        g_assert_cmphex(qtest_readl(s, last + 0xc), ==, 0x10);
        qtest_writel(s, base + 0xb8, 0xdeadbeef);
        g_assert_cmphex(qtest_readl(s, base + 0xb8), ==, 0);
        qtest_writel(s, base + 0x40, 0x43ff);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x48), ==, 0);
        qtest_writeb(s, base, 0);
        for (unsigned ns = 0; ns < 100; ns++) {
            qtest_clock_step(s, 1);
            qtest_readl(s, base + 0x48);
        }
        g_assert_cmpuint(qtest_readl(s, base + 0x48), ==, 5);
        qtest_writel(s, base + 0x4c, 4);
        g_assert_cmpuint(qtest_readl(s, base + 0x48), ==, 0);
        qtest_clock_step(s, 1000);
        g_assert_cmpuint(qtest_readl(s, base + 0x48), ==, 10);
        qtest_writel(s, base + 0x40, 0x8100); /* Fractional: 50MHz / 4. */
        qtest_writel(s, base + 0x4c, 0);
        qtest_clock_step(s, 800);
        g_assert_cmpuint(qtest_readl(s, base + 0x48), ==, 10);
        qtest_writel(s, base, 1);
        qtest_clock_step(s, 1000);
        g_assert_cmpuint(qtest_readl(s, base + 0x48), ==, 10);
        qtest_writel(s, base + 0xc, 1);
        qtest_writel(s, base + 0x10, 1);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
        qtest_writel(s, base, 0);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x48), ==, 0);
        g_assert_cmphex(qtest_readl(s, last + 0xc), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x18), ==, 0x120001);
        qtest_writel(s, base + 0x10, 1U << 31);
        g_assert_cmphex(qtest_readl(s, base + 0x14), ==, 0);
    }
    qtest_quit(s);
}

static void test_sent_interrupt_watchdog(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t base = 0xF4404000, ch = base + 0x480;
    const uint64_t src = 0xF4432638 + 9 * 4;
    qtest_writel(s, base, 0);
    qtest_writel(s, base + 0x40, 0x43ff);
    qtest_writel(s, ch, 1);
    qtest_writel(s, ch + 4, 2800); /* tick = 2us. */
    qtest_writel(s, ch + 0x30, 0x99999999);
    qtest_writel(s, ch + 0x2c, 0x3fff);
    qtest_writel(s, src, (1U << 23) | 61);
    /* All flag groups route to SR9; each repeated set generates a pulse. */
    for (unsigned bit = 0; bit < 14; bit++) {
        for (unsigned repeat = 0; repeat < 2; repeat++) {
            qtest_writel(s, ch + 0x24, 1U << bit);
            g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
            g_assert_cmphex(qtest_readl(s, base + 0x44), ==, 1U << 14);
            qtest_writel(s, src, (1U << 23) | (1U << 25) | 61);
            qtest_readl(s, ch + 0x20);
            g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
        }
        qtest_writel(s, ch + 0x28, 1U << bit);
        g_assert_cmphex(qtest_readl(s, base + 0x44), ==, 0);
    }
    qtest_writel(s, ch + 0x34, 3);
    qtest_clock_step(s, 2000);
    qtest_writel(s, base, 1);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, ch + 0x20), ==, 0);
    qtest_writel(s, base, 0);
    qtest_clock_step(s, 3999);
    g_assert_cmphex(qtest_readl(s, ch + 0x20), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, ch + 0x20), ==, 1U << 13);
    qtest_writel(s, src, (1U << 23) | (1U << 25) | 61);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_writel(s, ch + 0x28, 1U << 13);
    qtest_clock_step(s, 6000);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 1U << 24);
    qtest_writel(s, ch + 0x34, 0);
    qtest_writel(s, ch + 0x28, 1U << 13);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, ch + 0x20), ==, 0);
    qtest_quit(s);
}

#define CAN_BASE(m) (0xF4710000ULL + (m) * 0x20000)
#define CAN_RAM(m) (CAN_BASE(m) - 0x10000)
#define CAN_NODE(m, n) (CAN_BASE(m) + 0x200 + (n) * 0x400)

static void can_enable(QTestState *s, unsigned module)
{
    uint64_t b = CAN_BASE(module);
    uint32_t clk = qtest_readl(s, 0xF0064414);
    qtest_writel(s, 0xF0064414, (clk & ~0xf0000U) | 0x10000);
    clk = qtest_readl(s, 0xF0064420);
    qtest_writel(s, 0xF0064420, (clk & ~0x3fU) | 0x11);
    qtest_writel(s, b, 0);
    qtest_writel(s, b + 0x70, 0xc0000000);
    qtest_writel(s, b + 0x70, 0xc00000ff);
    qtest_writel(s, b + 0x70, 0xff);
}

static uint64_t reset_group_base(unsigned module)
{
    return module < 8 ? 0xf4401000ULL + module * 0x200 : CAN_BASE(module - 8);
}

static uint32_t reset_group_mask(unsigned module)
{
    return module == 12 ? 15 : 1u << (module % 4);
}

static void reset_group_mark(QTestState *s)
{
    for (unsigned module = 0; module < 13; module++) {
        uint64_t b = reset_group_base(module);

        if (module < 8) {
            qtest_writel(s, b, 0);
            qtest_writel(s, b + 0x148, 0x12345678);
        } else {
            can_enable(s, module - 8);
            qtest_writel(s, CAN_RAM(module - 8) + 0x100, 0xabcdef00 + module);
        }
        qtest_writel(s, b + 0xc, reset_group_mask(module) << 8);
        /* Both wrappers require Init/Config -> Run before Config. */
        qtest_writel(s, b + (module < 8 ? 0x20 : 0x18), 0xc);
        qtest_writel(s, b + (module < 8 ? 0x20 : 0x18), 9);
        g_assert_cmphex(qtest_readl(s, b + (module < 8 ? 0x20 : 0x18)), ==, 1);
    }
}

static void reset_group_check(QTestState *s, unsigned group, uint32_t status[13])
{
    qtest_clock_step(s, 1000);
    for (unsigned module = 0; module < 13; module++) {
        uint64_t b = reset_group_base(module);
        bool selected = reset_group_mask(module) & (1u << group);

        if (selected) {
            status[module] |= 1 | (1u << (8 + group));
        }
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, status[module]);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, reset_group_mask(module) << 8);
        g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + (module < 8 ? 0x20 : 0x18)),
                        ==, 1); /* BPI retained. */
        g_assert_cmphex(qtest_readl(s, b), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + (module < 8 ? 0x148 : 0x70)), ==,
                        selected ? 0 : module < 8 ? 0x12345678 : 0xff);
        if (module >= 8) {
            g_assert_cmphex(qtest_readl(s, CAN_RAM(module - 8) + 0x100),
                            ==, 0xabcdef00 + module);
        }
    }
    g_assert_cmphex(qtest_readl(s, 0xf0060104), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0xf00600fc), ==, 0);
    g_assert_cmphex(qtest_readl(s, CPU_PC(3)), ==, 0xa0012300);
    g_assert_cmphex(qtest_readl(s, CPU_BOOTCON(3)), ==, 0);
}

static void test_smm_reset_groups(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    uint32_t status[13] = { 0 };

    qtest_writel(s, CPU_PC(3), 0xa0012300);
    qtest_writel(s, CPU_BOOTCON(3), 0);
    qtest_writel(s, 0xf0060128, 0xdeadbeef);
    qtest_writel(s, 0xb0401000, 0x87654321);
    for (unsigned group = 0; group < 4; group++) {
        reset_group_mark(s);
        qtest_writel(s, 0xf0060114, (3 + group) << 24);
        qtest_writel(s, 0xf00600c0, 2);
        reset_group_check(s, group, status);
    }
    g_assert_cmphex(qtest_readl(s, CAN_BASE(4) + 0x14), ==, 0xf01);
    for (unsigned source = 0; source < 4; source++) {
        unsigned unit = source / 2;

        memset(status, 0, sizeof(status));
        for (unsigned module = 0; module < 13; module++) {
            qtest_writel(s, reset_group_base(module) + 0x10, 1u << 31);
        }
        reset_group_mark(s);
        smu_config(s, unit, 10, source, source & 1 ? 14 : 6);
        if (!(source & 1)) {
            qtest_writel(s, SMU_SAFE(unit), 0);
        }
        qtest_writel(s, 0xf0060114, (3 + source) << (9 + 3 * source));
        qtest_writel(s, SMU_SAFE(unit), (source << 4) | 6);
        reset_group_check(s, source, status);
    }
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0xd000), ==, 0);
        g_assert_cmpuint(qtest_readl(s, CPU_BASE(core) + 0x20), ==, 400);
    }
    g_assert_cmphex(qtest_readl(s, 0xf0060128), ==, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, 0xb0401000), ==, 0x87654321);
    qtest_system_reset(s);
    for (unsigned module = 0; module < 13; module++) {
        g_assert_cmphex(qtest_readl(s, reset_group_base(module) + 0x14), ==, 0);
    }
    qtest_quit(s);
}

static void test_stm_reset_groups(void)
{
    QTestState *s = qtest_init("-machine tc4z");

    qtest_writel(s, CPU_PC(3), 0xa0012300);
    qtest_writel(s, CPU_BOOTCON(3), 0);
    for (unsigned core = 0; core < 6; core++) {
        for (unsigned group = 0; group < 4; group++) {
            uint32_t status[13] = { 0 };
            uint64_t b = CPU_BASE(core);

            for (unsigned module = 0; module < 13; module++) {
                qtest_writel(s, reset_group_base(module) + 0x10, 1u << 31);
            }
            reset_group_mark(s);
            qtest_writeq(s, b + 0x20, 0);
            qtest_writel(s, b + 0x128, 0x000f000f);
            qtest_writel(s, b + 0x120, 5);
            qtest_writel(s, b + 0x124, 5); /* Simultaneous match, one request. */
            qtest_writel(s, b + 0x12c, 0);
            qtest_writel(s, b + 0x130, 15);
            qtest_writel(s, 0xf0060118, (3 + group) << (3 * core));
            qtest_clock_step(s, 99);
            for (unsigned module = 0; module < 13; module++) {
                g_assert_cmphex(qtest_readl(s, reset_group_base(module) + 0x14),
                                ==, 0);
            }
            qtest_clock_step(s, 1);
            qtest_writel(s, 0xf0060118, 0);
            reset_group_check(s, group, status);
            g_assert_cmpuint(qtest_readl(s, b + 0x20), ==, 55);
            g_assert_cmphex(qtest_readl(s, b + 0x12c), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x134), ==, 3);
        }
    }
    qtest_quit(s);
}

static void test_stm_reset_migration(void)
{
    bool legacy = g_getenv("QTEST_TC4Z_STM_RESET_LEGACY") != NULL;

    for (unsigned mode = 0; mode < (legacy ? 2 : 3); mode++) {
        g_autofree char *dir = g_dir_make_tmp("tc4z-stm-reset-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_TC4Z_STM_RESET_LEGACY" : NULL,
                                         "-machine tc4z", NULL, true);
        QTestState *to = qtest_init("-machine tc4z -incoming defer");
        const uint64_t b = CPU_BASE(5), qspi = 0xf4401000;
        int64_t now;

        qtest_writel(from, qspi, 0);
        qtest_writel(from, qspi + 0xc, 0x100);
        qtest_writel(from, qspi + 0x148, 0x12345678);
        qtest_writel(from, b + 0x128, 0x001f001f);
        qtest_writel(from, b + 0x120, 50);
        qtest_writel(from, b + 0x124, 50000);
        qtest_writel(from, 0xf0060118, 3u << 15);
        now = qtest_clock_step(from, 137);
        if (mode) {
            qtest_writel(from, b, 1);
            now = qtest_clock_step(from, 1000);
        }
        if (mode == 2) {
            qtest_set_irq_in(from, "/machine/soc/smm", "stm-reset", 5, 1);
            now = qtest_clock_step(from, 80);
            g_assert_cmphex(qtest_readl(from, qspi + 0x14), ==, 0x101);
            qtest_writel(from, qspi + 0x10, 1u << 31);
            qtest_writel(from, qspi + 0x148, 0x12345678);
        }
        qtest_clock_set(to, now);
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        if (mode == 2) {
            qtest_set_irq_in(to, "/machine/soc/smm", "stm-reset", 5, 1);
            qtest_clock_step(to, 100);
            g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
            qtest_set_irq_in(to, "/machine/soc/smm", "stm-reset", 5, 0);
            qtest_set_irq_in(to, "/machine/soc/smm", "stm-reset", 5, 1);
        } else {
            if (mode == 1) {
                qtest_clock_step(to, 1000);
                g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
                qtest_writel(to, b, 0);
            }
            qtest_clock_step(to, mode == 1 && legacy ? 879 : 862);
            g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
            qtest_clock_step(to, 1);
        }
        qtest_clock_step(to, 79);
        g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
        qtest_clock_step(to, 1);
        g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0x101);
        g_assert_cmphex(qtest_readl(to, qspi + 0x148), ==, 0);
        g_assert_cmphex(qtest_readl(to, 0xf0060104), ==, 4);
        g_assert_cmphex(qtest_readl(to, 0xf00600fc), ==, 0);
        qtest_system_reset(to);
        g_assert_cmphex(qtest_readl(to, 0xf0060118), ==, 0);
        qtest_clock_step(to, 1000);
        g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(dir);
    }
}

static void test_smm_reset_group_migration(void)
{
    for (unsigned gated = 0; gated < 2; gated++) {
        g_autofree char *directory = g_dir_make_tmp("tc4z-group-reset-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = qtest_init("-machine tc4z");
        QTestState *to = qtest_init("-machine tc4z -incoming defer");
        const uint64_t qspi = 0xf4401e00, can = CAN_BASE(4);

        can_enable(from, 4);
        qtest_writel(from, qspi, gated);
        qtest_writel(from, can, gated);
        qtest_writel(from, qspi + 0xc, 0x800);
        qtest_writel(from, can + 0xc, 0x800);
        qtest_writel(from, qspi + 0x148, 0x12345678);
        qtest_writel(from, CAN_RAM(4), 0xabcdef01);
        qtest_writel(from, 0xf0060114, 6u << 24);
        qtest_writel(from, 0xf00600c0, 2);
        qtest_set_irq_in(from, "/machine/soc", "reset-group", 3, 1);
        qtest_clock_set(to, qtest_clock_step(from, 20));
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
        g_assert_cmphex(qtest_readl(to, can + 0x14), ==, 0);
        if (gated) {
            qtest_clock_step(to, 1000);
            g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
            g_assert_cmphex(qtest_readl(to, can + 0x14), ==, 0);
            qtest_writel(to, qspi, 0);
            qtest_writel(to, can, 0);
        }
        qtest_clock_step(to, gated ? 39 : 19);
        g_assert_cmphex(qtest_readl(to, can + 0x14), ==, 0);
        qtest_clock_step(to, 1);
        g_assert_cmphex(qtest_readl(to, can + 0x14), ==, 0x801);
        g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
        qtest_clock_step(to, 40);
        g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0x801);
        g_assert_cmphex(qtest_readl(to, qspi + 0x148), ==, 0);
        g_assert_cmphex(qtest_readl(to, CAN_RAM(4)), ==, 0xabcdef01);
        qtest_writel(to, qspi + 0x10, 1u << 31);
        qtest_writel(to, can + 0x10, 1u << 31);
        qtest_set_irq_in(to, "/machine/soc", "reset-group", 3, 1);
        qtest_clock_step(to, 1000);
        g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0);
        g_assert_cmphex(qtest_readl(to, can + 0x14), ==, 0);
        qtest_set_irq_in(to, "/machine/soc", "reset-group", 3, 0);
        qtest_set_irq_in(to, "/machine/soc", "reset-group", 3, 1);
        qtest_clock_step(to, 80);
        g_assert_cmphex(qtest_readl(to, qspi + 0x14), ==, 0x801);
        g_assert_cmphex(qtest_readl(to, can + 0x14), ==, 0x801);
        g_assert_cmphex(qtest_readl(to, 0xf0060104), ==, 4);
        g_assert_cmphex(qtest_readl(to, 0xf00600fc), ==, 0);
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

static void can_configure(QTestState *s, unsigned module, unsigned node,
                          bool loop)
{
    uint64_t b = CAN_NODE(module, node);
    qtest_writel(s, b + 0x18, 3);
    qtest_writel(s, b + 0x18, 0x303 | (loop ? 0xa0 : 0));
    if (loop) {
        qtest_writel(s, b + 0x10, 0x10);
    }
    qtest_writel(s, b + 0x1c, 0); /* Three nominal clock ticks per bit. */
    qtest_writel(s, b + 0x80, 0x2a); /* Reject nonmatching/remote frames. */
    qtest_writel(s, b + 0x84, (1U << 16) | 0x100);
    qtest_writel(s, b + 0xa0, (1U << 24) | (2U << 16) | 0x400);
    qtest_writel(s, b + 0xb0, (2U << 16) | 0x800);
    qtest_writel(s, b + 0xbc, 0x777);
    qtest_writel(s, b + 0xac, 0x1000);
    qtest_writel(s, b + 0xc0, (2U << 16) | 0x2000);
    qtest_writel(s, b + 0xc8, 7);
    qtest_writel(s, b + 0xf0, (1U << 24) | (2U << 16) | 0x3000);
    qtest_writel(s, CAN_RAM(module) + 0x100,
                  (2U << 30) | (1U << 27) | (0x321U << 16) | 0x7ff);
    qtest_writel(s, b + 0xe0, 3);
    qtest_writel(s, b + 0xe4, 3);
    qtest_writel(s, b + 0x18, 0x300 | (loop ? 0xa0 : 0));
}

static void can_send(QTestState *s, unsigned module, uint32_t id,
                     uint32_t info, const uint8_t *data, unsigned len)
{
    uint64_t ram = CAN_RAM(module) + 0x2000;
    qtest_writel(s, ram, id);
    qtest_writel(s, ram + 4, info);
    qtest_memwrite(s, ram + 8, data, len);
    qtest_writel(s, CAN_NODE(module, 0) + 0xd0, 1);
}

static void test_smm_reset_group_active(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t qspi = 0xf4401800, can = CAN_BASE(0), node = CAN_NODE(0, 0);
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    qspi_test_clock(s);
    qtest_writel(s, qspi, 0);
    qtest_writel(s, qspi + 0x120, 0x540);
    qtest_writel(s, qspi + 0x114, 0x5a001600);
    qtest_writel(s, qspi + 0x148, 1u << 16);
    qtest_writel(s, qspi + 0x15c, 1 | (7u << 23) | (1u << 21));
    qtest_writeb(s, qspi + 0x160, 0xa6);
    qtest_writel(s, qspi + 0x110, 0x21004000);
    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    can_send(s, 0, 0x321u << 18, 8u << 16, data, sizeof(data));
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, node + 0xcc), ==, 1);
    g_assert_cmphex((qtest_readl(s, qspi + 0x140) >> 20) & 15, ==, 0);
    qtest_writel(s, qspi + 0xc, 0x300);
    qtest_writel(s, can + 0xc, 0x300);
    qtest_writel(s, 0xf0060114, 3u << 24);
    qtest_writel(s, 0xf00600c0, 2);
    qtest_clock_step(s, 20);
    /* Multiple accepted causes combine without extending the first reset. */
    qtest_writel(s, 0xf0060114, 4u << 24);
    qtest_writel(s, 0xf00600c0, 2);
    for (unsigned i = 0; i < 2; i++) {
        uint64_t b = i ? can : qspi;

        qtest_writel(s, b + 0xc, 0x301);
        qtest_writel(s, b + 0xc, 0); /* KRST is write-one-set. */
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 1);
        qtest_writel(s, b + 0x10, 1);
        qtest_writel(s, b + 0x10, 1u << 31);
    }
    qtest_clock_step(s, 19);
    g_assert_cmphex(qtest_readl(s, can + 0x14), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, can + 0x14), ==, 0x301);
    qtest_clock_step(s, 40);
    g_assert_cmphex(qtest_readl(s, qspi + 0x14), ==, 0x301);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, node + 0xcc), ==, 0);
    g_assert_cmphex(qtest_readl(s, node + 0xd8), ==, 0);
    g_assert_cmphex(qtest_readl(s, node + 0xa4), ==, 0);
    g_assert_cmphex(qtest_readl(s, CAN_RAM(0) + 0x400), ==, 0);
    g_assert_cmphex(qtest_readl(s, CAN_RAM(0) + 0x2008), ==, 0x04030201);
    g_assert_cmphex(qtest_readl(s, qspi + 0x140) & 0x0ff09fff, ==, 0);
    g_assert_cmphex(qtest_readl(s, qspi + 0x148), ==, 0);

    /* A kernel reset cancels RAM initialization and cannot be replaced by it. */
    for (unsigned order = 0; order < 2; order++) {
        can_enable(s, 0);
        qtest_writel(s, can + 0xc, 0x100);
        qtest_writel(s, can + 0x10, 1u << 31);
        qtest_writel(s, CAN_RAM(0), 0xa5a55a5a);
        qtest_writel(s, can + 0x70, 0xc00000ff);
        if (!order) {
            qtest_writel(s, can + 0x70, 0xe00000ff);
            g_assert_cmphex(qtest_readl(s, can + 0x70) & 0x10000000, !=, 0);
        }
        qtest_writel(s, 0xf0060114, 3u << 24);
        qtest_writel(s, 0xf00600c0, 2);
        if (order) {
            qtest_writel(s, can + 0x70, 0xe00000ff);
        }
        qtest_clock_step(s, 40);
        g_assert_cmphex(qtest_readl(s, can + 0x14), ==, 0x101);
        g_assert_cmphex(qtest_readl(s, can + 0x70), ==, 0);
        qtest_clock_step(s, 1000000);
        g_assert_cmphex(qtest_readl(s, CAN_RAM(0)), ==, 0xa5a55a5a);
    }
    qtest_quit(s);
}

static void can_counters(QTestState *s, unsigned module, unsigned node,
                         uint32_t timestamp, uint32_t timeout)
{
    uint64_t b = CAN_NODE(module, node);
    qtest_writel(s, b + 0x18, 0xa1);
    qtest_writel(s, b + 0x18, 0xa3);
    qtest_writel(s, b + 0x20, timestamp);
    qtest_writel(s, b + 0x28, timeout);
    qtest_writel(s, b + 0x24, 0);
    qtest_writel(s, b + 0x18, 0xa0);
}

static void test_can_timestamp(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = CAN_NODE(0, 0), src = 0xF4432C10 + 6 * 4;

    /* Exercise the counter on all twenty nodes and its sub-tick phase. */
    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned n = 0; n < 4; n++) {
            uint64_t node = CAN_NODE(m, n);
            can_configure(s, m, n, true);
            can_counters(s, m, n, 0x10001, 0); /* TCP=2: 60 ns. */
            qtest_clock_step(s, 59);
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 0);
            qtest_clock_step(s, 1);
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 1);
            qtest_writel(s, CAN_BASE(m), 1);
            qtest_clock_step(s, 6000);
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 1);
            qtest_writel(s, CAN_BASE(m), 0);
            qtest_clock_step(s, 60);
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 2);
            qtest_writel(s, node + 0x18, 0xa1);
        }
    }
    can_counters(s, 0, 0, 0x10001, 0);
    qtest_writel(s, b + 0x20, 0); /* Protected outside INIT/CCE. */
    g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0x10001);
    qtest_writel(s, b - 0x100 + 0x2c, 6U << 12); /* TSW group 11. */
    qtest_writel(s, src, (1U << 10) | 49);
    qtest_writel(s, b + 0x54, 1U << 16);
    qtest_clock_step(s, 60ULL * 65536);
    /* Read the interrupt controller first: wrap needs an actual timer. */
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    qtest_writel(s, b + 0x50, 1U << 16);
    qtest_writel(s, src, (1U << 25) | (1U << 10) | 49);
    qtest_clock_step(s, 60ULL * 65535 + 59);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 65535);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
    qtest_clock_step(s, 17);
    qtest_writeb(s, b + 0x24, 0xff); /* Any write clears, retaining phase. */
    qtest_clock_step(s, 42);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 1);
    can_counters(s, 0, 0, 0, 0);
    qtest_clock_step(s, 10000000);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    qtest_writel(s, b + 0x18, 0xa1);
    qtest_writel(s, b + 0x18, 0xa3);
    qtest_writel(s, b + 0x1c, 0x10101); /* 2 * (1 + 2 + 2) = 10 clocks. */
    qtest_writel(s, b + 0x20, 0xf0001); /* TCP=16: 1600 ns. */
    qtest_writel(s, b + 0x18, 0xa0);
    qtest_clock_step(s, 1599);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 1);
    qtest_quit(s);
}

static void test_can_activity(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint8_t data[] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned n = 0; n < 4; n++) {
            uint64_t b = CAN_NODE(m, n), ram = CAN_RAM(m) + 0x2000;
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x18, ==, 0);
            can_configure(s, m, n, true);
            /* The unchanged customer's MCAL requires ACT != 0 to start. */
            g_assert_cmphex(qtest_readb(s, b + 0x44) & 0x18, ==, 8);
            qtest_writel(s, b + 0x44, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x18, ==, 8);
            qtest_writel(s, ram, 0x321U << 18);
            qtest_writel(s, ram + 4, 8U << 16);
            qtest_memwrite(s, ram + 8, data, sizeof(data));
            qtest_writel(s, b + 0xd0, 1);
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x18, ==, 0x18);
            qtest_clock_step(s, 3840);
            g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 1);
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x18, ==, 8);
            qtest_writel(s, b + 0x18, 0x3a1);
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x18, ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_can_timeout(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = CAN_NODE(0, 0), src = 0xF4432C10 + 7 * 4;
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    qtest_writel(s, b - 0x100 + 0x30, 7U << 20); /* TOO group 5. */
    qtest_writel(s, src, (1U << 10) | 49);
    qtest_writel(s, b + 0x54, 1U << 18);
    can_counters(s, 0, 0, 0, (10U << 16) | 1);
    qtest_clock_step(s, 299);
    g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 10);
    qtest_writel(s, b + 0x50, 1U << 18);
    qtest_writel(s, src, (1U << 25) | (1U << 10) | 49);
    qtest_clock_step(s, 90);
    g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 7);
    qtest_writel(s, b + 0x2c, 0xdead); /* Continuous software reload. */
    g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 10);
    qtest_writel(s, b + 0x18, 0xa1); /* INIT pauses without CCE reset. */
    qtest_clock_step(s, 3000);
    g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 10);
    qtest_writel(s, b + 0x18, 0xa0);
    qtest_clock_step(s, 300);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
    /* A sticky interrupt may span many periods; counter still autoreloads. */
    qtest_clock_step(s, 3000000090ULL);
    g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 7);

    for (unsigned source = 1; source <= 3; source++) {
        uint64_t status = b + (source == 1 ? 0xf4 :
                              source == 2 ? 0xa4 : 0xb4);
        uint64_t ack = status + 4;
        can_counters(s, 0, 0, 0, (10U << 16) | (source << 1) | 1);
        qtest_writel(s, CAN_RAM(0) + 0x100,
            (2U << 30) | ((source == 3 ? 2U : 1U) << 27) |
            (0x321U << 16) | 0x7ff);
        qtest_writel(s, b + 0x50, UINT32_MAX);
        qtest_clock_step(s, 3000);
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 10);
        can_send(s, 0, 0x321U << 18, (8U << 16) | (1U << 23), data, 8);
        qtest_clock_step(s, 3510); /* 117-bit frame: start the FIFO timer at EOF. */
        g_assert_cmphex(qtest_readl(s, status) & 63, ==, 1);
        qtest_clock_step(s, 150);
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 5);
        qtest_writel(s, b + 0x2c, 0); /* FIFO modes ignore reload writes. */
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 5);
        qtest_clock_step(s, 150);
        g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 18), !=, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 0);
        qtest_writel(s, b + 0x50, 1U << 18);
        qtest_clock_step(s, 3000);
        g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 18), ==, 0);
        qtest_writel(s, ack, 0); /* Empty FIFO reloads TOP and stops. */
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 10);
        qtest_clock_step(s, 3000);
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 10);
    }
    can_counters(s, 0, 0, 1, 10U << 16); /* ETOC disabled. */
    qtest_clock_step(s, 3000);
    g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 10);
    qtest_quit(s);
}

static void test_can_frame_timestamp(void)
{
    QTestState *s = qtest_init("-object can-bus,id=can0 -machine tc4z,canbus=can0");
    const uint64_t tx = CAN_NODE(0, 0), rx = CAN_NODE(1, 0);
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    can_enable(s, 0);
    can_enable(s, 1);
    can_configure(s, 0, 0, true);
    can_configure(s, 1, 0, false);
    can_counters(s, 0, 0, 1, 0);
    can_counters(s, 1, 0, 1, 0);
    qtest_writel(s, tx + 0x18, 0x81);
    qtest_writel(s, tx + 0x18, 0x83);
    qtest_writel(s, tx + 0x18, 0x80); /* External loopback also reaches bus. */
    qtest_writel(s, rx + 0x18, 1);
    qtest_writel(s, rx + 0x18, 3);
    qtest_writel(s, rx + 0x18, 0);
    qtest_clock_step(s, 300);
    can_send(s, 0, 0x321U << 18, (8U << 16) | (1U << 23), data, 8);
    qtest_clock_step(s, 3840);
    g_assert_cmphex(qtest_readl(s, CAN_RAM(0) + 0x404) & 0xffff, ==, 10);
    g_assert_cmphex(qtest_readl(s, CAN_RAM(0) + 0x3004) & 0xffff, ==, 10);
    /* External transport has delivery time, not a bit-level SOF timestamp. */
    g_assert_cmphex(qtest_readl(s, CAN_RAM(1) + 0x404) & 0xffff, ==, 127);
    g_assert_cmphex(qtest_readl(s, tx + 0x24), ==, 138);
    qtest_quit(s);
}

static void test_can_counter_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t b = CAN_NODE(0, 0);
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    can_enable(from, 0);
    can_configure(from, 0, 0, true);
    can_counters(from, 0, 0, 0x10001, (100U << 16) | 1);
    qtest_clock_step(from, 420);
    can_send(from, 0, 0x321U << 18, (8U << 16) | (1U << 23), data, 8);
    qtest_clock_step(from, 13);
    g_assert_cmphex(qtest_readl(from, b + 0x24), ==, 7);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 45);
    g_assert_cmphex(qtest_readl(to, b + 0x24), ==, 7);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, b + 0x24), ==, 8);
    g_assert_cmphex(qtest_readl(to, b + 0x2c), ==, 92);
    qtest_clock_step(to, 3780);
    g_assert_cmphex(qtest_readl(to, b + 0xcc), ==, 0);
    g_assert_cmphex(qtest_readl(to, CAN_RAM(0) + 0x404) & 0xffff, ==, 7);
    g_assert_cmphex(qtest_readl(to, CAN_RAM(0) + 0x3004) & 0xffff, ==, 7);
    qtest_clock_step(to, 1740);
    g_assert_cmphex(qtest_readl(to, b + 0x50) & (1U << 18), !=, 0);
    g_assert_cmphex(qtest_readl(to, b + 0x2c), ==, 100);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_can_external_timestamp(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t b = CAN_NODE(0, 0), ccr = b - 0x100 + 0x38;
    const uint64_t src = 0xF4432C10 + 6 * 4;
    const uint8_t data[12] = { 1, 2, 3, 4 };

    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned n = 0; n < 4; n++) {
            uint64_t node = CAN_NODE(m, n), timer = node - 0xc8;
            can_configure(s, m, n, true);
            can_counters(s, m, n, 2, 0);
            qtest_writel(s, timer, 0xc100); /* Reset has priority over start. */
            g_assert_cmphex(qtest_readl(s, timer), ==, 0x4100);
            qtest_clock_step(s, 100);
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 0);
            qtest_writel(s, timer, 0x8100); /* fMCANH / 2, 20 ns. */
            qtest_clock_step(s, 39);
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 1);
            qtest_clock_step(s, 1);
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 2);
            qtest_writel(s, node + 0x24, 0); /* External value is read-only. */
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 2);
            qtest_writel(s, timer, 0x100);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, node + 0x24), ==, 2);
        }
    }
    qtest_writel(s, ccr, 0xc000);
    qtest_writel(s, ccr, 0x8000);
    qtest_writel(s, b - 0x100 + 0x2c, 6U << 12);
    qtest_writel(s, src, (1U << 10) | 49);
    qtest_writel(s, b + 0x54, 1U << 16);
    qtest_clock_step(s, 655360);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    qtest_writel(s, b + 0x50, 1U << 16);
    /* Wrapper clock remains active when M_CAN is in INIT. */
    qtest_writel(s, b + 0x18, 0xa1);
    qtest_clock_step(s, 100);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 10);
    qtest_writel(s, b + 0x18, 0xa0);
    qtest_writel(s, CAN_BASE(0), 1);
    qtest_clock_step(s, 100);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 10);
    qtest_writel(s, CAN_BASE(0), 0);
    /* CAN FD captures the external counter, independently of TSCC.TCP. */
    qtest_writel(s, b + 0x18, 0xa1);
    qtest_writel(s, b + 0x18, 0xa3);
    qtest_writel(s, b + 0x18, 0x3a0);
    can_send(s, 0, 0x321U << 18, 0xa90000, data, sizeof(data));
    qtest_clock_step(s, 200000); /* FD12; timestamp still captures SOF. */
    g_assert_cmphex(qtest_readl(s, CAN_RAM(0) + 0x404), ==, 0x29000a);
    g_assert_cmphex(qtest_readl(s, CAN_RAM(0) + 0x3004), ==, 0x69000a);
    qtest_writel(s, ccr, 0xc000);
    qtest_writel(s, ccr, 0x8000);
    uint32_t clock = qtest_readl(s, 0xF0064414);
    qtest_writel(s, 0xF0064414, (clock & ~0xf0000U) | 0x20000);
    qtest_clock_step(s, 13); /* 50 MHz leaves a partial clock. */
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    qtest_writel(s, 0xF0064414, clock);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 1);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 2);
    clock = qtest_readl(s, 0xF0064420);
    qtest_writel(s, 0xF0064420, clock & ~0x3fU); /* fASYNi off. */
    qtest_clock_step(s, 100);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 12);
    qtest_quit(s);
}

static void test_can_timestamp_trigger(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t b = CAN_NODE(0, 3), ccr = b - 0xc8;

    can_enable(s, 0);
    can_configure(s, 0, 3, true);
    can_counters(s, 0, 3, 2, (10U << 16) | 1);
    for (unsigned source = 1; source <= 3; source++) {
        unsigned index = 9 + source - 1;
        qtest_writel(s, ccr, (source << 18) | 0xc100);
        qtest_writel(s, ccr, (source << 18) | 0x8100);
        qtest_clock_step(s, 90);
        g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
        /* TOCV still uses nominal bit time even with external timestamp. */
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 7 - 3 * (source - 1));
        for (unsigned round = 0; round < 4; round++) {
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", index, 0);
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", index, 1);
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", index, 1);
            g_assert_cmphex(qtest_readl(s, b + 0x24), ==, (round + 1) / 2);
        }
        unsigned other = 9 + source % 3;
        qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", other, 0);
        qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", other, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 2);
    }
    qtest_quit(s);
}

static void test_can_external_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-ext-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t b0 = CAN_NODE(0, 0), b1 = CAN_NODE(0, 1);

    can_enable(from, 0);
    can_configure(from, 0, 0, true);
    can_configure(from, 0, 1, true);
    can_counters(from, 0, 0, 2, 0);
    can_counters(from, 0, 1, 2, 0);
    qtest_writel(from, b0 - 0xc8, 0x8100);
    qtest_writel(from, b1 - 0xc8, 0x48100);
    qtest_set_irq_in(from, "/machine/soc/can0", "timer-trigger", 3, 1);
    qtest_clock_step(from, 52);
    g_assert_cmphex(qtest_readl(from, b0 + 0x24), ==, 2);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 6);
    g_assert_cmphex(qtest_readl(to, b0 + 0x24), ==, 2);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, b0 + 0x24), ==, 3);
    /* A restored high pin is not a new edge; half-prescaler also survives. */
    qtest_set_irq_in(to, "/machine/soc/can0", "timer-trigger", 3, 1);
    g_assert_cmphex(qtest_readl(to, b1 + 0x24), ==, 0);
    qtest_set_irq_in(to, "/machine/soc/can0", "timer-trigger", 3, 0);
    qtest_set_irq_in(to, "/machine/soc/can0", "timer-trigger", 3, 1);
    g_assert_cmphex(qtest_readl(to, b1 + 0x24), ==, 1);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void can_egtm_setup(QTestState *s, unsigned module, unsigned node,
                           unsigned select)
{
    unsigned channel = 15 - ((module * 4 + node) % 8);
    uint64_t cluster = 0xF9080000 + (select - 4) * 0x20000;
    uint64_t tom = cluster + 0x1000 + channel * 0x40;
    uint64_t tgc = cluster + 0x1430 + (channel / 8) * 0x80;
    uint32_t enable = 2U << (2 * (channel % 8));
    uint64_t b = CAN_NODE(module, node);
    uint64_t mux = 0xF90E1480 + (module * 4 + node) * 4;

    /* HOST_TRIG may have reapplied an earlier channel's retained command. */
    qtest_writel(s, tgc + 0x44, enable >> 1);
    qtest_writel(s, tgc + 0x4c, enable >> 1);
    can_configure(s, module, node, true);
    can_counters(s, module, node, 2, 0);
    qtest_writel(s, b - 0xc8, 0xc000);
    qtest_writel(s, b - 0xc8, 0xc8000); /* eGTM trigger, no prescale. */
    qtest_writel(s, tom, 1U << 11);
    qtest_writel(s, tom + 0xc, 1000);
    qtest_writel(s, tom + 0x10, 250);
    qtest_writel(s, tom + 0x14, 0);
    qtest_writel(s, mux, 0xfffffff0U | select);
    g_assert_cmphex(qtest_readl(s, mux), ==, select);
    qtest_writel(s, tgc + 0x40, enable);
    qtest_writel(s, tgc + 0x48, enable);
    qtest_writel(s, tgc, 1);
}

static void test_can_egtm_trigger(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");

    egtm_setup(s);
    for (unsigned module = 0; module < 5; module++) {
        can_enable(s, module);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t b = CAN_NODE(module, node);
            uint64_t mux = 0xF90E1480 + (module * 4 + node) * 4;
            unsigned channel = 15 - ((module * 4 + node) % 8);
            for (unsigned select = 4; select <= 6; select++) {
                uint64_t tgc = 0xF9081430 + (select - 4) * 0x20000 +
                               (channel / 8) * 0x80;
                g_test_message("CAN%u node%u TOM select%u", module, node, select);
                can_egtm_setup(s, module, node, select);
                g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
                qtest_clock_step(s, 9999);
                g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
                qtest_clock_step(s, 1);
                g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 1);
                qtest_clock_step(s, 2500);
                g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 1);
                qtest_clock_step(s, 7500);
                g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 2);
                qtest_writel(s, CAN_BASE(module), 1);
                qtest_clock_step(s, 20000);
                g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 2);
                qtest_writel(s, CAN_BASE(module), 0);
                qtest_clock_step(s, 10000);
                g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 3);
                qtest_writel(s, mux, 0);
                qtest_clock_step(s, 10000);
                g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 3);
                qtest_writel(s, tgc + 0x44, 1U << (2 * (channel % 8)));
                qtest_writel(s, tgc + 0x4c, 1U << (2 * (channel % 8)));
            }
        }
    }
    qtest_quit(s);
}

static void test_can_egtm_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-egtm-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t b = CAN_NODE(0, 0);

    egtm_setup(from);
    can_enable(from, 0);
    can_egtm_setup(from, 0, 0, 4);
    qtest_clock_step(from, 11000);
    g_assert_cmphex(qtest_readl(from, b + 0x24), ==, 1);
    g_assert_cmphex(qtest_readl(from, 0xF90813d8), ==, 1);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 1499);
    g_assert_cmphex(qtest_readl(to, 0xF90813d8), ==, 0);
    g_assert_cmphex(qtest_readl(to, b + 0x24), ==, 1);
    qtest_clock_step(to, 7500);
    g_assert_cmphex(qtest_readl(to, b + 0x24), ==, 2);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void can_tsu_config(QTestState *s, unsigned node, uint32_t config)
{
    uint64_t b = CAN_NODE(0, node);
    qtest_writel(s, b + 0x18, 0xa1);
    qtest_writel(s, b + 0x18, 0xa3);
    qtest_writel(s, b + 0x164, config);
    qtest_writel(s, b + 0x18, 0x4a0);
}

static void test_can_tsu_timebase(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = CAN_NODE(0, 0);

    can_enable(s, 0);
    for (unsigned node = 0; node < 4; node++) {
        uint64_t n = CAN_NODE(0, node);
        can_configure(s, 0, node, true);
        can_tsu_config(s, node, node ? 0xff03 : 0x103);
        g_assert_cmphex(qtest_readl(s, n + 0x160), ==, 0x10081114);
        g_assert_cmphex(qtest_readl(s, n + 0x16c), ==, 0xe000);
        g_assert_cmphex(qtest_readl(s, n + 0x164), ==, node ? 0xff03 : 0x101);
        qtest_writel(s, n + 0x164, 0); /* CCE protected. */
    }
    qtest_writel(s, b + 0x1b0, 0xfffffff0);
    g_assert_cmphex(qtest_readl(s, b + 0x1b0), ==, 0);
    qtest_clock_step(s, 20ULL * 0xfffffff0);
    qtest_clock_step(s, 13);
    g_assert_cmphex(qtest_readl(s, CAN_NODE(0, 2) + 0x1b0), ==, 0xfffffff0);
    qtest_clock_step(s, 7);
    for (unsigned node = 0; node < 4; node++) {
        g_assert_cmphex(qtest_readl(s, CAN_NODE(0, node) + 0x1b0), ==, 0xfffffff1);
    }
    qtest_clock_step(s, 300);
    g_assert_cmphex(qtest_readl(s, b + 0x1b0), ==, 0);
    qtest_writel(s, CAN_BASE(0), 1);
    qtest_clock_step(s, 300);
    g_assert_cmphex(qtest_readl(s, b + 0x1b0), ==, 0);
    qtest_writel(s, CAN_BASE(0), 0);
    qtest_clock_step(s, 20 * 37 + 13);
    g_assert_cmphex(qtest_readl(s, b + 0x1b0), ==, 37);
    qtest_writeb(s, b + 0x1b1, 0xab);
    g_assert_cmphex(qtest_readl(s, b + 0x1b0), ==, 0);
    qtest_clock_step(s, 19);
    g_assert_cmphex(qtest_readl(s, b + 0x1b0), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x1b0), ==, 1);
    qtest_writel(s, b + 0x170, 0xdeadbeef);
    qtest_writel(s, b + 0x168, UINT32_MAX);
    qtest_writel(s, b + 0x16c, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, b + 0x170), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x16c), ==, 0xe000);
    can_tsu_config(s, 0, 0x100);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, b + 0x1b0), ==, 0);
    qtest_quit(s);
}

static void test_can_tsu_capture(void)
{
    for (unsigned sof = 0; sof <= 1; sof++) {
        QTestState *s = qtest_init("-machine tc4z");
        const uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);
        const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        uint32_t filter = (2U << 30) | (1U << 27) | (0x321U << 16) | 0x7ff;

        can_enable(s, 0);
        can_configure(s, 0, 0, true);
        can_tsu_config(s, 0, 1 | (sof << 2));
        qtest_writel(s, b + 0x1b0, 100);
        qtest_clock_step(s, 1000);
        qtest_writel(s, ram + 0x100, filter | (1U << 15)); /* SSYNC. */
        qtest_clock_step(s, 100);
        can_send(s, 0, 0x321U << 18, 0xabc8cd00, data, sizeof(data));
        qtest_clock_step(s, 3840);
        g_assert_cmphex(qtest_readl(s, ram + 0x404), ==, 0x80010);
        g_assert_cmphex(qtest_readl(s, ram + 0x3004), ==, 0xab48cd11);
        g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 3);
        g_assert_cmphex(qtest_readl(s, b + 0x16c), ==, 0xe002);
        g_assert_cmphex(qtest_readl(s, b + 0x170), ==, sof ? 110 : 461);
        g_assert_cmphex(qtest_readl(s, b + 0x174), ==, sof ? 110 : 461);
        g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 3); /* DELE=0. */
        /* TC4Z SFR: G2INTR is F4710134; PORTCTRL is F471014C. */
        qtest_writel(s, 0xf4710134, 1U << 10);
        qtest_readl(s, b + 0x170);
        g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 3);
        qtest_writel(s, 0xf471014c, 0xfffffcff); /* DELE and reserved bits. */
        g_assert_cmphex(qtest_readl(s, 0xf471014c), ==, 0x407);
        qtest_readl(s, b + 0x170);
        g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 2);
        qtest_readb(s, b + 0x175);
        g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 0);
        qtest_writel(s, b + 0xa8, 0);
        qtest_writel(s, b + 0xf8, 0);
        qtest_writel(s, ram + 0x100, filter); /* No capture without SSYNC/TSCE. */
        can_send(s, 0, 0x321U << 18, 0xab88cd00, data, sizeof(data));
        qtest_clock_step(s, 3840);
        g_assert_cmphex(qtest_readl(s, ram + 0x44c), ==, 0x80000);
        g_assert_cmphex(qtest_readl(s, ram + 0x300c), ==, 0xab48cd00);
        g_assert_cmphex(qtest_readl(s, b + 0x16c), ==, 0xe002);
        /* Wide markers are also available with WMM=1 and UTSU=0. */
        qtest_writel(s, b + 0x18, 0x4a1);
        qtest_writel(s, b + 0x18, 0x4a3);
        qtest_writel(s, b + 0x20, 1);
        qtest_writel(s, b + 0x18, 0x8a0);
        can_send(s, 0, 0x321U << 18, 0xab88cd00, data, sizeof(data));
        qtest_clock_step(s, 3840);
        g_assert_cmphex(qtest_readl(s, ram + 0x3004), ==, 0xab48cd00);
        qtest_quit(s);
    }
}

static void test_can_tsu_overwrite(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    can_tsu_config(s, 0, 1);
    for (unsigned i = 0; i < 17; i++) {
        can_send(s, 0, 0x321U << 18, 0xc80000, data, sizeof(data));
        qtest_clock_step(s, 3840);
    }
    /* Even when the event FIFO is full, successful TSCE/EFC frames capture. */
    g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 0x1ffff);
    g_assert_cmphex(qtest_readl(s, b + 0x16c), ==, 0xe001);
    g_assert_cmphex(qtest_readl(s, b + 0x170), ==, 16 * 384 + 351);
    qtest_writel(s, b - 0x100 + 0x4c, 1U << 10);
    qtest_readl(s, b + 0x170);
    g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 0xfffe);
    qtest_writel(s, b + 0x168, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 0xfffe);
    qtest_writel(s, b + 0x18, 0x4a1);
    qtest_writel(s, b + 0x18, 0x4a3);
    qtest_writel(s, b + 0x88, 0x10200);
    qtest_writel(s, ram + 0x200, (1U << 29) | 0x1abcde);
    qtest_writel(s, ram + 0x204, (2U << 30) | (1U << 29) | 0x1fffffff);
    qtest_writel(s, b + 0x18, 0x4a0);
    can_send(s, 0, (1U << 30) | 0x1abcde, 8U << 16, data, sizeof(data));
    qtest_clock_step(s, 200000); /* Extended frame, capture slot check. */
    g_assert_cmphex(qtest_readl(s, ram + 0x404), ==, 0x80011);
    g_assert_cmphex(qtest_readl(s, b + 0x16c), ==, 0xe002);
    g_assert_cmphex(qtest_readl(s, b + 0x168) & 0x20002, ==, 0x20002);
    qtest_quit(s);
}

static void test_can_tsu_bus(void)
{
    QTestState *s = qtest_init("-object can-bus,id=can0 -machine tc4z,canbus=can0");
    const uint64_t tx = CAN_NODE(0, 0), rx = CAN_NODE(0, 1), ram = CAN_RAM(0);
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    can_enable(s, 0);
    for (unsigned node = 0; node < 2; node++) {
        uint64_t b = CAN_NODE(0, node);
        can_configure(s, 0, node, false);
        can_tsu_config(s, node, node ? 0xff07 : 5);
        qtest_writel(s, b + 0x18, 0x4a1);
        qtest_writel(s, b + 0x18, 0x4a3);
        qtest_writel(s, b + 0x18, 0x400); /* Use the external CAN bus. */
    }
    qtest_writel(s, ram + 0x100,
        (2U << 30) | (1U << 27) | (0x321U << 16) | 0x87ff);
    qtest_clock_step(s, 100);
    can_send(s, 0, 0x321U << 18, 0xc80000, data, sizeof(data));
    qtest_clock_step(s, 3840);
    g_assert_cmphex(qtest_readl(s, tx + 0xd8), ==, 1);
    g_assert_cmphex(qtest_readl(s, rx + 0xa4) & 127, ==, 1);
    g_assert_cmphex(qtest_readl(s, ram + 0x404), ==, 0x80010);
    g_assert_cmphex(qtest_readl(s, ram + 0x3004), ==, 0x480010);
    g_assert_cmphex(qtest_readl(s, tx + 0x170), ==, 10);
    /* Whole-frame delivery approximates Rx SOF; TBCS still uses TSU0 time. */
    g_assert_cmphex(qtest_readl(s, rx + 0x170), ==, 361);
    g_assert_cmphex(qtest_readl(s, rx + 0x1b0), ==, 394);
    qtest_quit(s);
}

static void test_can_tsu_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-tsu-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    can_enable(from, 0);
    can_configure(from, 0, 0, true);
    can_tsu_config(from, 0, 0x105); /* 20 ns counter, SOF. */
    qtest_writel(from, ram + 0x100,
        (2U << 30) | (1U << 27) | (0x321U << 16) | 0x87ff);
    qtest_clock_step(from, 100);
    can_send(from, 0, 0x321U << 18, 0xc80000, data, sizeof(data));
    qtest_clock_step(from, 13);
    g_assert_cmphex(qtest_readl(from, b + 0x1b0), ==, 5);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 5);
    g_assert_cmphex(qtest_readl(to, b + 0x1b0), ==, 5);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, b + 0x1b0), ==, 6);
    qtest_clock_step(to, 3820);
    g_assert_cmphex(qtest_readl(to, b + 0x1b0), ==, 197);
    g_assert_cmphex(qtest_readl(to, b + 0x170), ==, 5);
    g_assert_cmphex(qtest_readl(to, b + 0x174), ==, 5);
    g_assert_cmphex(qtest_readl(to, b + 0x168), ==, 3);
    g_assert_cmphex(qtest_readl(to, b + 0x16c), ==, 0xe002);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void can_timed_tx_setup(QTestState *s)
{
    const uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);

    qtest_writel(s, b + 0x18, 0xa1);
    qtest_writel(s, b + 0x18, 0xa3);
    qtest_writel(s, b + 0x80, 0);
    qtest_writel(s, b + 0x84, 0);
    qtest_writel(s, b + 0xc0, (4U << 16) | 0x2000);
    qtest_writel(s, b + 0xa0, (4U << 16) | 0x400);
    qtest_writel(s, b + 0xf0, (4U << 16) | 0x3000);
    qtest_writel(s, b + 0x18, 0xa0);
    for (unsigned slot = 1; slot < 4; slot++) {
        qtest_writel(s, ram + 0x2000 + slot * 72, (0x320 + slot) << 18);
        qtest_writel(s, ram + 0x2004 + slot * 72, 0x880000);
        qtest_writel(s, ram + 0x2008 + slot * 72, 0x11223300 | slot);
    }
}

static void test_can_timed_tx(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t b = CAN_NODE(0, 0), timer = b - 0xc4, ram = CAN_RAM(0);

    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    can_timed_tx_setup(s);
    for (unsigned i = 0; i < 3; i++) {
        g_assert_cmphex(qtest_readl(s, timer + i * 4), ==, (i + 1) << 16);
        qtest_writel(s, timer + i * 4, 0xffff0000 | 1999);
        g_assert_cmphex(qtest_readl(s, timer + i * 4), ==,
                        (1U << 24) | ((i + 1) << 16) | 1999);
    }
    qtest_clock_step(s, 19999);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 14);
    qtest_clock_step(s, 11520);
    g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 14);
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 3);
    for (unsigned i = 0; i < 3; i++) {
        g_assert_cmphex(qtest_readl(s, ram + 0x408 + i * 72), ==, 0x11223301 + i);
    }
    qtest_writel(s, b + 0xa8, 2);
    qtest_writel(s, b + 0xf8, 2);
    /* Clock gate holds the remaining time; the next reload is periodic. */
    qtest_writel(s, CAN_BASE(0), 1);
    qtest_clock_step(s, 20000);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
    qtest_writel(s, CAN_BASE(0), 0);
    qtest_clock_step(s, 8480);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 14);
    for (unsigned i = 0; i < 3; i++) {
        qtest_writeb(s, timer + i * 4 + 3, 0); /* Stop without changing RELOAD. */
    }
    qtest_clock_step(s, 40000);
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 3);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
    /* RELOAD=0 disables even when STRT=1; unavailable buffers do not transmit. */
    qtest_writel(s, timer, 1U << 24);
    qtest_writel(s, b + 0x18, 0xa1);
    qtest_writel(s, b + 0x18, 0xa3);
    qtest_writel(s, b + 0xc0, (2U << 16) | 0x2000);
    qtest_writel(s, b + 0x18, 0xa0);
    qtest_writel(s, timer + 4, (1U << 24) | 1999);
    qtest_clock_step(s, 40000);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 0);
    qtest_quit(s);
}

static void test_can_tx_trigger_input(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t b = CAN_NODE(0, 0), timer = b - 0xc4;

    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    can_timed_tx_setup(s);
    for (unsigned source = 1; source <= 3; source++) {
        qtest_writel(s, b - 0xc8, (source << 18) | 0x100); /* TPSC=2, STSTART=0. */
        qtest_writel(s, timer, (1U << 24) | 1);
        for (unsigned edge = 0; edge < 4; edge++) {
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", source - 1, 0);
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", source - 1, 1);
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", source - 1, 1);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, edge == 3 ? 2 : 0);
        }
        qtest_clock_step(s, 3840);
        g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 2);
        g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 1);
        qtest_writel(s, b + 0xa8, source - 1);
        qtest_writel(s, b + 0xf8, source - 1);
    }
    qtest_quit(s);
}

static void test_can_egtm_tx(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);

    egtm_setup(s);
    can_enable(s, 0);
    can_egtm_setup(s, 0, 0, 4);
    can_timed_tx_setup(s);
    qtest_writel(s, b - 0xc8, 0xc8100); /* eGTM / 2. */
    qtest_writel(s, b - 0xc4, (1U << 24) | 1);
    qtest_clock_step(s, 39999);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 2);
    qtest_clock_step(s, 3840);
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 1);
    g_assert_cmphex(qtest_readl(s, ram + 0x408), ==, 0x11223301);
    g_assert_cmphex(qtest_readl(s, ram + 0x3004) & 0xffff, ==, 2);
    qtest_quit(s);
}

static void test_can_tx_trigger_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-trigger-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t b = CAN_NODE(0, 0);

    can_enable(from, 0);
    can_configure(from, 0, 0, true);
    can_timed_tx_setup(from);
    qtest_writel(from, b - 0xc4, (1U << 24) | 1999);
    qtest_clock_step(from, 1234);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 18764);
    g_assert_cmphex(qtest_readl(to, b + 0xcc), ==, 0);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, b + 0xcc), ==, 2);
    qtest_clock_step(to, 3840);
    g_assert_cmphex(qtest_readl(to, CAN_RAM(0) + 0x408), ==, 0x11223301);
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

static void test_can_rx_timeout(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t b = CAN_NODE(m, node), timer = b - 0xb8;
            uint64_t src = 0xf4432c10 + m * 0x40 + 8;

            /* Wrapper timeout runs with INIT=1 and STSTART=0. */
            qtest_writel(s, b - 0xc8, 0x100); /* fMCANH / 2: 20 ns. */
            qtest_writel(s, b - 0xd0, 2U << 20); /* RETI -> line 2. */
            qtest_writel(s, src, (1U << 25) | (1U << 10) | 50);
            qtest_writel(s, timer, 0xff800005); /* TE cannot be set by SW. */
            g_assert_cmphex(qtest_readl(s, timer), ==, 5);
            qtest_clock_step(s, 35);
            qtest_writel(s, CAN_BASE(m), 1);
            qtest_clock_step(s, 10000);
            g_assert_cmphex(qtest_readl(s, timer), ==, 5);
            qtest_writel(s, CAN_BASE(m), 0);
            qtest_clock_step(s, 64);
            g_assert_cmphex(qtest_readl(s, timer), ==, 5);
            qtest_clock_step(s, 1);
            g_assert_cmphex(qtest_readl(s, timer), ==, 0x800005);
            g_assert_cmphex(qtest_readl(s, b - 0xd8) & 32, ==, 32);
            g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
            qtest_writeb(s, timer + 2, 0xc0); /* Enable pending TE, preserve it. */
            g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
            qtest_writeb(s, timer + 2, 0x40); /* TE W0C does not restart. */
            qtest_writel(s, src, (1U << 25) | (1U << 10) | 50);
            qtest_clock_step(s, 10000);
            g_assert_cmphex(qtest_readl(s, timer), ==, 0x400005);
            g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
            qtest_writew(s, timer, 0); /* RELOAD=0 disables the timer. */
        }
    }
    qtest_quit(s);
}

static void test_can_rx_timeout_receive(void)
{
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    for (unsigned mode = 0; mode < 3; mode++) {
        for (unsigned enabled = 0; enabled < 2; enabled++) {
            QTestState *s = qtest_init("-machine tc4z");
            const uint64_t b = CAN_NODE(0, 0), timer = b - 0xb8;
            uint32_t event = 1U << (mode == 2 ? 19 : mode * 4);
            unsigned action = mode == 2 ? 7 : mode + 1;
            can_enable(s, 0);
            can_configure(s, 0, 0, true);
            qtest_writel(s, CAN_RAM(0) + 0x100,
                (2U << 30) | (action << 27) | (0x321U << 16) |
                (mode == 2 ? 0 : 0x7ff));
            qtest_writel(s, b + 0x54, enabled ? event : 0);
            qtest_writel(s, timer, 1000); /* 10 us receive supervision. */
            can_send(s, 0, 0x321U << 18, 8U << 16, data, sizeof(data));
            qtest_clock_step(s, 3510);
            g_assert_cmphex(qtest_readl(s, b + 0x50) & event, ==, event);
            if (!enabled) {
                qtest_clock_step(s, 6489);
                g_assert_cmphex(qtest_readl(s, timer) & 0x800000, ==, 0);
                qtest_clock_step(s, 1);
                g_assert_cmphex(qtest_readl(s, timer) & 0x800000, !=, 0);
            } else {
                qtest_clock_step(s, 4999);
                g_assert_cmphex(qtest_readl(s, b + 0x50) & event, ==, event);
                qtest_clock_step(s, 1); /* Half interval clears receive flags. */
                g_assert_cmphex(qtest_readl(s, b + 0x50) & event, ==, 0);
                qtest_writel(s, b + (mode == 2 ? 0x98 : 0xa8 + mode * 16),
                              mode == 2 ? 1 : 0);
                can_send(s, 0, 0x321U << 18, 8U << 16, data, sizeof(data));
                qtest_clock_step(s, 3510); /* New edge reloads the timeout. */
                can_send(s, 0, 0x320U << 18, 8U << 16, data, sizeof(data));
                qtest_clock_step(s, 9999); /* Rejected frame must not reload. */
                g_assert_cmphex(qtest_readl(s, timer) & 0x800000, ==, 0);
                qtest_clock_step(s, 1);
                g_assert_cmphex(qtest_readl(s, timer) & 0x800000, !=, 0);
            }
            qtest_quit(s);
        }
    }
}

static void test_can_rx_timeout_trigger(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    const uint64_t b = CAN_NODE(0, 0), timer = b - 0xb8;
    can_enable(s, 0);
    for (unsigned source = 1; source <= 3; source++) {
        qtest_writel(s, b - 0xc8, (source << 18) | 0x100);
        qtest_writel(s, timer, 3);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, timer), ==, 3);
        for (unsigned edge = 0; edge < 6; edge++) {
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", source - 1, 0);
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", source - 1, 1);
            qtest_set_irq_in(s, "/machine/soc/can0", "timer-trigger", source - 1, 1);
            g_assert_cmphex(qtest_readl(s, timer), ==, edge == 5 ? 0x800003 : 3);
        }
    }
    qtest_quit(s);
}

static void test_can_rx_timeout_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-rxtout-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z");
    QTestState *to = qtest_init("-machine tc4z -incoming defer");
    const uint64_t timer = CAN_NODE(0, 0) - 0xb8;
    can_enable(from, 0);
    qtest_writel(from, timer, 1000);
    qtest_writel(from, CAN_NODE(0, 1) - 0xc8, 0x40100);
    qtest_writel(from, timer + 0x400, 3);
    qtest_set_irq_in(from, "/machine/soc/can0", "timer-trigger", 3, 1);
    qtest_clock_step(from, 1234);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 8764);
    g_assert_cmphex(qtest_readl(to, timer), ==, 1000);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, timer), ==, 0x8003e8);
    qtest_set_irq_in(to, "/machine/soc/can0", "timer-trigger", 3, 1);
    for (unsigned edge = 0; edge < 5; edge++) {
        qtest_set_irq_in(to, "/machine/soc/can0", "timer-trigger", 3, 0);
        qtest_set_irq_in(to, "/machine/soc/can0", "timer-trigger", 3, 1);
        g_assert_cmphex(qtest_readl(to, timer + 0x400), ==, edge == 4 ? 0x800003 : 3);
    }
    qtest_quit(to);
    qtest_quit(from);
    g_unlink(path);
    g_rmdir(directory);
}

#ifndef _WIN32
static QTestState *can_stream_start(int *host_fd)
{
    int sockets[2];
    QTestState *s;
    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
    /* The child must not inherit the host end, or host close cannot send EOF. */
    g_assert_cmpint(fcntl(sockets[0], F_SETFD, FD_CLOEXEC), ==, 0);
    /* This test advances peripheral time without firmware servicing WTU. */
    s = qtest_initf("-machine tc4z,canbus=wirebus -object can-bus,id=wirebus "
        "-global tc4z-soc.watchdog-boot-firmware=off "
        "-chardev socket,id=wire,fd=%d "
        "-object can-host-chardev,id=canpeer,canbus=wirebus,chardev=wire", sockets[1]);
    close(sockets[1]);
    *host_fd = sockets[0];
    can_enable(s, 0);
    can_configure(s, 0, 0, false);
    /* Accept standard and extended messages through FIFO0. */
    qtest_writel(s, CAN_NODE(0, 0) + 0x18, 0x301);
    qtest_writel(s, CAN_NODE(0, 0) + 0x18, 0x303);
    qtest_writel(s, CAN_NODE(0, 0) + 0x80, 0);
    qtest_writel(s, CAN_NODE(0, 0) + 0x18, 0x300);
    return s;
}

static uint64_t can_stream_stat(QTestState *s, const char *property)
{
    QDict *reply = qtest_qmp(s, "{'execute':'qom-get', 'arguments': {"
                            "'path':'/objects/canpeer', 'property':%s}}", property);
    uint64_t value;
    g_assert_true(qdict_haskey(reply, "return"));
    value = qdict_get_int(reply, "return");
    qobject_unref(reply);
    return value;
}

static void can_stream_wait_rx(QTestState *s, unsigned frames)
{
    int64_t deadline = g_get_monotonic_time() + 2000000;
    while (can_stream_stat(s, "rx-frames") < frames &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    g_assert_cmpuint(can_stream_stat(s, "rx-frames"), ==, frames);
}

static void test_can_stream(void)
{
    int fd;
    QTestState *s = can_stream_start(&fd);
    const uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);
    uint8_t payload[64], record[76], received[64];
    const uint32_t ids[] = { 0x321, 0x321, 0x801abcde, 0x40000321 };
    const uint8_t dlc[] = { 8, 15, 9, 8 }, flags[] = { 0, 0x11, 0x13, 0 };

    for (unsigned i = 0; i < sizeof(payload); i++) {
        payload[i] = i ^ 0x5a;
    }
    for (unsigned round = 0; round < 4; round++) {
        unsigned length = round == 0 ? 8 : round == 1 ? 64 : round == 2 ? 12 : 0;
        uint32_t id = round == 2 ? 0xc01abcde : 0x321U << 18;
        uint32_t info = (dlc[round] << 16) | (round ? 3U << 20 : 0) | (1U << 23);
        GPollFD pfd = { .fd = fd, .events = G_IO_IN };
        if (round == 3) {
            id |= 1U << 29; /* RTR overrides FDF and BRS. */
        }
        can_send(s, 0, id, info, payload, length);
        qtest_clock_step(s, 200000);
        g_assert_cmpint(g_poll(&pfd, 1, 2000), ==, 1);
        g_assert_cmpint(recv(fd, record, sizeof(record), MSG_WAITALL), ==, sizeof(record));
        g_assert_cmpmem(record, 4, "CAN1", 4);
        g_assert_cmphex((uint32_t)ldl_be_p(record + 4), ==, ids[round]);
        g_assert_cmphex(record[8], ==, dlc[round]);
        g_assert_cmphex(record[9], ==, flags[round]);
        g_assert_cmphex(lduw_be_p(record + 10), ==, 0);
        g_assert_cmpmem(record + 12, length, payload, length);
        for (unsigned i = length; i < 64; i++) {
            g_assert_cmphex(record[12 + i], ==, 0);
        }
        g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 1);
        g_assert_cmphex(qtest_readl(s, ram + 0x3000 + (round % 2) * 8), ==, id);
        g_assert_cmphex(qtest_readl(s, ram + 0x3004 + (round % 2) * 8) & 0x300000,
                        ==, (round == 1 || round == 2) ? 0x300000 : 0);
        qtest_writel(s, b + 0xf8, round % 2);
        /* Host echoes the actual wire record, fragmented within its magic. */
        g_assert_cmpint(send(fd, record, 3, 0), ==, 3);
        g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 0);
        g_assert_cmpint(send(fd, record + 3, sizeof(record) - 3, 0), ==, sizeof(record) - 3);
        can_stream_wait_rx(s, round + 1);
        g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 1);
        qtest_memread(s, ram + 0x408 + (round % 2) * 72, received, length);
        g_assert_cmpmem(received, length, payload, length);
        qtest_writel(s, b + 0xa8, round % 2);
    }
    g_assert_cmpuint(can_stream_stat(s, "tx-frames"), ==, 4);
    g_assert_cmpuint(can_stream_stat(s, "rx-invalid"), ==, 0);
    /* Error-passive ESI is present even if software left the Tx ESI bit zero. */
    qtest_qmp_assert_success(s,
        "{'execute':'object-del','arguments':{'id':'canpeer'}}");
    can_send(s, 0, 0x321U << 18, 0xa80000, payload, 8);
    qtest_clock_step(s, 16 * 5000); /* FD8, no BRS: <5 us per attempt. */
    g_assert_cmphex(qtest_readl(s, b + 0x40) & 255, ==, 128);
    qtest_qmp_assert_success(s, "{'execute':'object-add','arguments':{"
        "'qom-type':'can-host-chardev','id':'canpeer','canbus':'wirebus','chardev':'wire'}}");
    qtest_clock_step(s, 200000);
    GPollFD pfd = { .fd = fd, .events = G_IO_IN };
    g_assert_cmpint(g_poll(&pfd, 1, 2000), ==, 1);
    g_assert_cmpint(recv(fd, record, sizeof(record), MSG_WAITALL), ==, sizeof(record));
    g_assert_cmphex(record[9], ==, 0x12);
    g_assert_cmphex(qtest_readl(s, ram + 0x3000) & 0x80000000, !=, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x40) & 255, ==, 127);
    close(fd);
    /* Allow CLOSED to reach the frontend before attempting another frame. */
    g_usleep(10000);
    can_send(s, 0, 0x321U << 18, 8U << 16, payload, 8);
    qtest_clock_step(s, 200000);
    g_assert_cmphex(qtest_readl(s, b + 0x44) & 7, ==, 3); /* No false host ACK. */
    qtest_qmp_assert_success(s,
        "{'execute':'object-del','arguments':{'id':'canpeer'}}");
    qtest_quit(s);
}

static void test_can_stream_invalid(void)
{
    int fd;
    QTestState *s = can_stream_start(&fd);
    uint8_t record[76] = { 'C', 'A', 'N', '1' }, bad[76], pair[152];
    const uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);
    stl_be_p(record + 4, 0x321);
    record[8] = 8;
    record[12] = 0xab;
    g_assert_cmpint(send(fd, "bad", 3, 0), ==, 3);
    for (unsigned type = 0; type < 6; type++) {
        memcpy(bad, record, sizeof(bad));
        switch (type) {
        case 0: bad[8] = 16; break;
        case 1: bad[9] = 0x80; break;
        case 2: bad[10] = 1; break;
        case 3: stl_be_p(bad + 4, 0x800); break;
        case 4: stl_be_p(bad + 4, 0x40000321); bad[9] = 0x10; break;
        case 5: stl_be_p(bad + 4, 0x20000321); break;
        }
        g_assert_cmpint(send(fd, bad, sizeof(bad), 0), ==, sizeof(bad));
    }
    memcpy(pair, record, sizeof(record));
    record[12] = 0xcd;
    memcpy(pair + sizeof(record), record, sizeof(record));
    g_assert_cmpint(send(fd, pair, sizeof(pair), 0), ==, sizeof(pair));
    can_stream_wait_rx(s, 2);
    g_assert_cmpuint(can_stream_stat(s, "rx-invalid"), ==, 9);
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 2);
    g_assert_cmphex(qtest_readb(s, ram + 0x408), ==, 0xab);
    g_assert_cmphex(qtest_readb(s, ram + 0x450), ==, 0xcd);
    close(fd);
    qtest_quit(s);
}
#endif

static void test_can_sfr_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    static const uint32_t reset[] = {
        0x10000003, 0, UINT32_MAX, 0xff, 0x00ff00ff, 0x00ff00ff,
    };

    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_BASE(m);

        can_enable(s, m);
        for (unsigned group = 0; group < 5; group++) {
            uint64_t apu = b + (group == 4 ? 0x30 : 0x100 + group * 0x400);

            for (unsigned i = 0; i < ARRAY_SIZE(reset); i++) {
                g_assert_cmphex(qtest_readl(s, apu + 4 * i), ==, reset[i]);
            }
            qtest_writel(s, b + 0x1c, 0xc);
            qtest_writel(s, apu, 0);
            g_assert_cmphex(qtest_readl(s, apu), ==, reset[0]);
            qtest_writeb(s, b + 0x1c, 9);
            qtest_writel(s, apu, 0x10010003);
            qtest_writeb(s, apu + 1, 0x55);
            g_assert_cmphex(qtest_readl(s, apu), ==, 0x10015503);
            qtest_writel(s, apu + 4, UINT32_MAX);
            qtest_writel(s, apu + 16, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, apu + 4), ==, 0xff);
            g_assert_cmphex(qtest_readl(s, apu + 16), ==, 0x00ff00ff);
            if (group < 4) {
                qtest_writel(s, apu + 0x20, 0x103);
                qtest_writel(s, apu + 0x24, 0x203);
                qtest_writel(s, apu + 0x154, 5);
            }
        }
        qtest_writel(s, b + 0x18, 0xdc00000c);
        qtest_writel(s, b, 1);
        g_assert_cmphex(qtest_readl(s, b), ==, 0);
        qtest_writew(s, b + 0x18, 9);
        g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 0x5c000001);
        qtest_writel(s, b + 0xc, 1);
        qtest_writel(s, b + 0x10, 1);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 0x5c000001);
        g_assert_cmphex(qtest_readl(s, b + 0x1c), ==, 1);
        for (unsigned group = 0; group < 5; group++) {
            uint64_t apu = b + (group == 4 ? 0x30 : 0x100 + group * 0x400);

            g_assert_cmphex(qtest_readl(s, apu), ==, 0x10015503);
            g_assert_cmphex(qtest_readl(s, apu + 4), ==, 0xff);
            if (group < 4) {
                g_assert_cmphex(qtest_readl(s, apu + 0x20), ==, 0x100);
                g_assert_cmphex(qtest_readl(s, apu + 0x24), ==, 0x200);
                g_assert_cmphex(qtest_readl(s, apu + 0x154), ==, 0);
            }
        }
        qtest_system_reset(s);
        for (unsigned group = 0; group < 5; group++) {
            uint64_t apu = b + (group == 4 ? 0x30 : 0x100 + group * 0x400);

            for (unsigned i = 0; i < ARRAY_SIZE(reset); i++) {
                g_assert_cmphex(qtest_readl(s, apu + 4 * i), ==, reset[i]);
            }
        }
        g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x1c), ==, 0);
    }
    qtest_quit(s);
}

static void test_can_sfr_dma_apu(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t ram = 0xb0408000;

    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned m = 0; m < 5; m++) {
            uint32_t b = CAN_BASE(m);

            can_enable(s, m);
            for (unsigned group = 0; group < 5; group++) {
                uint32_t apu = b + (group == 4 ? 0x30 : 0x100 + group * 0x400);
                uint32_t reg = group == 4 ? b + 0x74 : apu + 0x154;

                for (unsigned read = 0; read < 2; read++) {
                    for (unsigned tagoff = 0; tagoff < 8; tagoff++) {
                        unsigned tag = (unit ? 32 : 16) + tagoff;

                        for (unsigned allow = 0; allow < 2; allow++) {
                            uint32_t masks[2] = { 1U << 28, 0 };
                            uint32_t error;

                            masks[tag / 32] |= allow ? 1U << (tag & 31) : 0;
                            qtest_writel(s, apu + (read ? 8 : 0), masks[0]);
                            qtest_writel(s, apu + (read ? 12 : 4), masks[1]);
                            qtest_writel(s, reg, read ? 5 : 0);
                            qtest_writel(s, ram, read ? 0xa5a5a5a5 : 5);
                            error = apu_dma_move(s, unit, 1 | (tagoff << 24),
                                                read ? reg : ram, read ? ram : reg);
                            g_assert_cmphex(error, ==, allow ? 0 : 1U << (read ? 16 : 17));
                            g_assert_cmphex(qtest_readl(s, read ? ram : reg), ==,
                                            allow ? 5 : read ? 0xa5a5a5a5 : 0);
                        }
                    }
                }
                for (unsigned i = 0; i < 4; i++) {
                    qtest_writel(s, apu + 4 * i, (i & 1) ? 0xff : UINT32_MAX);
                }
                for (unsigned prs = 0; prs < 2; prs++) {
                    for (unsigned read = 0; read < 2; read++) {
                        for (unsigned id = 0; id < 8; id++) {
                            for (unsigned valid = 0; valid < 2; valid++) {
                                uint32_t pid = prs ? id << 4 : id;
                                uint32_t field = apu + (prs ? 20 : 16);
                                uint32_t error;

                                pid |= valid ? (prs ? 0x80 : 8) : 0;
                                qtest_writel(s, field, 0x00ff00ff & ~(1U << (id + (read ? 0 : 16))));
                                qtest_writel(s, reg, read ? 5 : 0);
                                qtest_writel(s, ram, read ? 0xa5a5a5a5 : 5);
                                error = apu_dma_move(s, unit, 1 | (pid << 16),
                                                    read ? reg : ram, read ? ram : reg);
                                g_assert_cmphex(error, ==, valid ? 1U << (read ? 16 : 17) : 0);
                                g_assert_cmphex(qtest_readl(s, read ? ram : reg), ==,
                                                !valid ? 5 : read ? 0xa5a5a5a5 : 0);
                                qtest_writel(s, field, 0x00ff00ff);
                            }
                        }
                    }
                }
                qtest_writel(s, ram, 3);
                g_assert_cmphex(apu_dma_move(s, unit, 0, ram, reg), ==, 0);
                if (group < 4) {
                    /* STARTADR is SV/E; the same user's IE write is legal. */
                    g_assert_cmphex(apu_dma_move(s, unit, 0, ram, apu + 0x20), ==, 1U << 17);
                    qtest_writel(s, apu, 1U << 28);
                    qtest_writel(s, apu + 4, 0);
                    g_assert_cmphex(apu_dma_move(s, unit, 0, ram, apu + 0x100), ==, 0);
                    g_assert_cmphex(qtest_readl(s, apu + 0x100), ==, 0x33081114);
                    g_assert_cmphex(apu_dma_move(s, unit, 0, ram, apu + 0x2b0), ==, 0);
                }
            }
        }
    }
    /* A denied read must not clear DELE timestamp status. */
    qtest_system_reset(s);
    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    can_tsu_config(s, 0, 1);
    {
        const uint32_t b = CAN_NODE(0, 0), apu = b - 0x100;
        const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

        qtest_writel(s, CAN_RAM(0) + 0x100,
                     (2U << 30) | (1U << 27) | (0x321U << 16) | (1U << 15) | 0x7ff);
        can_send(s, 0, 0x321U << 18, 0xabc8cd00, data, sizeof(data));
        qtest_clock_step(s, 3840);
        qtest_writel(s, apu + 0x4c, 0x400);
        g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 3);
        qtest_writel(s, apu + 8, 1U << 28);
        g_assert_cmphex(apu_dma_move(s, 0, 1, b + 0x170, ram), ==, 1U << 16);
        g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 3);
        qtest_writel(s, apu + 8, (1U << 28) | (1U << 16));
        g_assert_cmphex(apu_dma_move(s, 0, 1, b + 0x170, ram), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x168), ==, 2);
    }
    qtest_quit(s);
}

static void test_can_sfr_protection_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-sfr-prot-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");
    static const uint32_t values[] = {
        0x10010003, 1, UINT32_MAX, 0x55, 0x00aa0055, 0x005500aa,
    };

    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_BASE(m);

        can_enable(from, m);
        for (unsigned group = 0; group < 5; group++) {
            uint64_t apu = b + (group == 4 ? 0x30 : 0x100 + group * 0x400);

            for (unsigned i = 0; i < ARRAY_SIZE(values); i++) {
                qtest_writel(from, apu + 4 * i, values[i]);
            }
            if (group < 4) {
                qtest_writel(from, apu + 0x20, 0x100);
                qtest_writel(from, apu + 0x24, 0x200);
            }
        }
        qtest_writel(from, b + 0x18, 0xdc00000c);
        qtest_writel(from, b + 0x1c, 0xdc00000c);
    }
    qtest_clock_set(to, qtest_clock_step(from, 137));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_BASE(m);

        qtest_writel(to, b, 1);
        g_assert_cmphex(qtest_readl(to, b), ==, 0);
        g_assert_cmphex(qtest_readl(to, b + 0x18), ==, 0x5c000004);
        g_assert_cmphex(qtest_readl(to, b + 0x1c), ==, 0x5c000004);
        for (unsigned group = 0; group < 5; group++) {
            uint64_t apu = b + (group == 4 ? 0x30 : 0x100 + group * 0x400);

            qtest_writel(to, apu, 0);
            for (unsigned i = 0; i < ARRAY_SIZE(values); i++) {
                g_assert_cmphex(qtest_readl(to, apu + 4 * i), ==, values[i]);
            }
            if (group < 4) {
                qtest_writel(to, apu + 0x20, 0x300);
                g_assert_cmphex(qtest_readl(to, apu + 0x20), ==, 0x100);
                g_assert_cmphex(qtest_readl(to, apu + 0x24), ==, 0x200);
            }
        }
        qtest_writeb(to, b + 0x1c, 9);
        qtest_writel(to, b + 0x100, 1U << 28);
        g_assert_cmphex(qtest_readl(to, b + 0x100), ==, 1U << 28);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void can_status_send(QTestState *s, unsigned module, unsigned node,
                            unsigned flags)
{
    uint64_t b = CAN_NODE(module, node), ram = CAN_RAM(module) + 0x2000;

    /* Deliberately misses the configured 0x321 acceptance filter. */
    qtest_writel(s, ram, (0x322U << 18) | ((flags & 4) ? 1U << 31 : 0));
    qtest_writel(s, ram + 4, (8U << 16) | ((flags & 1) ? 1U << 21 : 0) |
                             ((flags & 2) ? 1U << 20 : 0));
    qtest_writel(s, b + 0xd0, 1);
    qtest_clock_step(s, 100000);
}

static void can_status_no_retry(QTestState *s, unsigned module)
{
    uint64_t b = CAN_NODE(module, 0);

    can_configure(s, module, 0, false);
    qtest_writel(s, b + 0x18, 0x301);
    qtest_writel(s, b + 0x18, 0x303);
    qtest_writel(s, b + 0x18, 0x340); /* DAR: exactly one ACK error per request. */
}

static void test_can_protocol_status(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t dma_ram = 0xb0408000;

    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t b = CAN_NODE(m, node), apu = b - 0x100;
            uint32_t psr;

            can_configure(s, m, node, true);
            can_status_send(s, m, node, 7); /* FD, BRS, ESI. */
            g_assert_cmphex(qtest_readl(s, b + 0xd8) & 1, ==, 1);
            g_assert_cmphex(qtest_readl(s, b + 0x50) & 0x11, ==, 0);
            psr = qtest_readl(s, b + 0x44);
            g_assert_cmphex(psr & 0x3f07, ==, 0x3800);
            g_assert_cmphex(qtest_readl(s, b + 0x44), ==, psr); /* DELE=0. */
            can_status_send(s, m, node, 0); /* Classic preserves FD flags. */
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x3f07, ==, 0x3800);
            can_status_send(s, m, node, 1); /* New FD replaces ESI/BRS. */
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x3f07, ==, 0x2000);
            qtest_writel(s, apu + 0x4c, 0x400);
            qtest_writel(s, apu + 8, 1U << 28);
            g_assert_cmphex(apu_dma_move(s, 0, 1, b + 0x44, dma_ram), ==, 1U << 16);
            /* The rejected DMA read did not clear status. This allowed read does. */
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x7f07, ==, 0x2000);
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x7f07, ==, 0x707);
            can_status_send(s, m, node, 1);
            /* No BRS transfer occurred after clearing, so DLEC remains seven. */
            qtest_writel(s, apu + 8, (1U << 28) | (1U << 16));
            g_assert_cmphex(apu_dma_move(s, 0, 1, b + 0x44, dma_ram), ==, 0);
            g_assert_cmphex(qtest_readl(s, dma_ram) & 0x7f07, ==, 0x2700);
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x7f07, ==, 0x707);
            qtest_writel(s, apu + 8, UINT32_MAX);
            can_status_send(s, m, node, 7);
            /* A byte read returns the old selected lane and clears the PSR. */
            g_assert_cmphex(qtest_readb(s, b + 0x45) & 0x7f, ==, 0x38);
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x7f07, ==, 0x707);
        }
    }
    qtest_quit(s);
}

static void test_can_error_logging(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t dma_ram = 0xb0408000;

    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_NODE(m, 0), apu = b - 0x100;

        can_enable(s, m);
        can_status_no_retry(s, m);
        for (unsigned i = 1; i <= 17; i++) {
            unsigned count = MIN(i, 16);

            can_status_send(s, m, 0, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x40), ==, (count << 16) | (count * 8));
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x44) & 7, ==, 3);
        }
        qtest_writel(s, apu + 0x4c, 0x400);
        qtest_writel(s, apu + 8, 1U << 28);
        g_assert_cmphex(apu_dma_move(s, 0, 1, b + 0x40, dma_ram), ==, 1U << 16);
        g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0x00100080);
        g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0x80);
        g_assert_cmphex(qtest_readl(s, b + 0x44) & 7, ==, 3);
        g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x707, ==, 0x707);
        qtest_writel(s, apu + 8, UINT32_MAX);
        qtest_writel(s, apu + 0x4c, 0);
    }
    qtest_system_reset(s);
    can_enable(s, 0);
    can_status_no_retry(s, 0);
    for (unsigned i = 0; i < 16; i++) {
        can_status_send(s, 0, 0, 0);
    }
    /* Eight acknowledged frames reduce TEC by eight, then one ACK failure
     * restores it. This creates real CEL increments without writing a read-only
     * register or relying on the passive ACK exception to increment CEL. */
    for (unsigned count = 17; count <= 256; count++) {
        uint64_t b = CAN_NODE(0, 0);

        /* can_configure starts by setting CCE. A running node must first
         * enter INIT or the protected TEST.LBCK setup is ignored. */
        qtest_writel(s, b + 0x18, qtest_readl(s, b + 0x18) | 1);
        can_configure(s, 0, 0, true);
        for (unsigned i = 0; i < 8; i++) {
            can_status_send(s, 0, 0, 0);
            g_assert_cmphex(qtest_readl(s, b + 0xd8) & 1, ==, 1);
        }
        g_assert_cmphex(qtest_readl(s, b + 0x40) & 255, ==, 120);
        can_status_no_retry(s, 0);
        can_status_send(s, 0, 0, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x40), ==, (MIN(count, 255) << 16) | 128);
        g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 22), ==,
                        count == 256 ? 1U << 22 : 0);
    }
    qtest_writel(s, CAN_NODE(0, 0) + 0x50, 1U << 22);
    g_assert_cmphex(qtest_readl(s, CAN_NODE(0, 0) + 0x50) & (1U << 22), ==, 0);
    qtest_writel(s, CAN_NODE(0, 0) - 0xb4, 0x400);
    g_assert_cmphex(qtest_readl(s, CAN_NODE(0, 0) + 0x40), ==, 0x00ff0080);
    g_assert_cmphex(qtest_readl(s, CAN_NODE(0, 0) + 0x40), ==, 0x80);
    qtest_quit(s);
}

static void test_can_protocol_status_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-status-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    for (unsigned m = 0; m < 5; m++) {
        can_enable(from, m);
        can_status_no_retry(from, m);
        can_status_send(from, m, 0, 0);
        can_configure(from, m, 1, true);
        can_status_send(from, m, 1, 7);
        qtest_writel(from, CAN_NODE(m, 0) - 0xb4, 0x400);
        qtest_writel(from, CAN_NODE(m, 1) - 0xb4, 0x400);
    }
    qtest_clock_set(to, qtest_clock_step(from, 137));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_NODE(m, 0), rx = CAN_NODE(m, 1);

        g_assert_cmphex(qtest_readl(to, b + 0x40), ==, 0x00010008);
        g_assert_cmphex(qtest_readl(to, b + 0x40), ==, 8);
        g_assert_cmphex(qtest_readl(to, b + 0x44) & 0x707, ==, 0x703);
        g_assert_cmphex(qtest_readl(to, b + 0x44) & 0x707, ==, 0x707);
        g_assert_cmphex(qtest_readl(to, rx + 0x44) & 0x3f07, ==, 0x3800);
        g_assert_cmphex(qtest_readl(to, rx + 0x44) & 0x7f07, ==, 0x707);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void can_error_state_config(QTestState *s, unsigned module,
                                   unsigned node, bool loop)
{
    uint64_t b = CAN_NODE(module, node);

    qtest_writel(s, b + 0x18, qtest_readl(s, b + 0x18) | 1);
    can_configure(s, module, node, loop);
    if (!loop) {
        qtest_writel(s, b + 0x18, 0x301);
        qtest_writel(s, b + 0x18, 0x303);
        qtest_writel(s, b + 0x18, 0x340);
    }
}

static void test_can_error_states(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    const uint32_t event_mask = 3U << 23;

    for (unsigned m = 0; m < 5; m++) {
        uint64_t src = 0xf4432c10ULL + (m * 16 + 7) * 4;

        can_enable(s, m);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t b = CAN_NODE(m, node);

            can_error_state_config(s, m, node, false);
            qtest_writel(s, b - 0xd4, 7U << 12); /* EP/EW are in group 11. */
            qtest_writel(s, b + 0x54, event_mask);
            qtest_writel(s, b - 0xb4, (node & 1) ? 0x400 : 0);
            for (unsigned count = 1; count <= 17; count++) {
                unsigned tec = MIN(count * 8, 128);
                uint32_t state = (tec >= 96 ? 0x40 : 0) | (tec >= 128 ? 0x20 : 0);
                uint32_t event = count == 12 ? 1U << 24 : count == 16 ? 1U << 23 : 0;

                qtest_writel(s, b + 0x50, UINT32_MAX);
                qtest_writel(s, src, (1U << 25) | (1U << 10) | 49);
                can_status_send(s, m, node, 0);
                g_assert_cmphex(qtest_readl(s, b + 0x40) & 255, ==, tec);
                g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x60, ==, state);
                g_assert_cmphex(qtest_readl(s, b + 0x50) & event_mask, ==, event);
                g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==,
                                event ? 1U << 24 : 0);
                /* Clearing an edge flag cannot change the current level or
                 * immediately retrigger it when the level remains unchanged. */
                qtest_writel(s, b + 0x50, event_mask);
                g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x60, ==, state);
                g_assert_cmphex(qtest_readl(s, b + 0x50) & event_mask, ==, 0);
            }
            can_error_state_config(s, m, node, true);
            qtest_writel(s, b + 0x54, event_mask);
            for (unsigned count = 1; count <= 34; count++) {
                unsigned tec = 128 - count;
                uint32_t event = count == 1 ? 1U << 23 : count == 33 ? 1U << 24 : 0;

                qtest_writel(s, b + 0x50, UINT32_MAX);
                qtest_writel(s, src, (1U << 25) | (1U << 10) | 49);
                can_status_send(s, m, node, 0);
                g_assert_cmphex(qtest_readl(s, b + 0xd8) & 1, ==, 1);
                g_assert_cmphex(qtest_readl(s, b + 0x40) & 255, ==, tec);
                g_assert_cmphex(qtest_readl(s, b + 0x44) & 0x60, ==, tec >= 96 ? 0x40 : 0);
                g_assert_cmphex(qtest_readl(s, b + 0x50) & event_mask, ==, event);
                g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==,
                                event ? 1U << 24 : 0);
            }
            qtest_writel(s, b + 0x50, UINT32_MAX);
            qtest_writel(s, b + 0x54, 0);
        }
        qtest_writel(s, CAN_BASE(m) + 0xc, 1);
        qtest_writel(s, CAN_BASE(m) + 0x10, 1);
        qtest_clock_step(s, 1000);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t b = CAN_NODE(m, node);

            g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x44), ==, 0x707);
            g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_can_error_states_migration(void)
{
    for (unsigned legacy = 0; legacy < 2; legacy++) {
        if (legacy && !g_getenv("QTEST_TC4Z_CAN_ERROR_LEGACY")) {
            continue;
        }
        g_autofree char *directory = g_dir_make_tmp("tc4z-can-error-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_TC4Z_CAN_ERROR_LEGACY" : NULL,
            "-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
        QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

        for (unsigned m = 0; m < 5; m++) {
            uint64_t b = CAN_NODE(m, 0);

            can_enable(from, m);
            can_error_state_config(from, m, 0, false);
            for (unsigned i = 0; i < 16; i++) {
                can_status_send(from, m, 0, 0);
            }
            g_assert_cmphex(qtest_readl(from, b + 0x40) & 255, ==, 128);
            g_assert_cmphex(qtest_readl(from, b + 0x44) & 0x60, ==, legacy ? 0 : 0x60);
            qtest_writel(from, b + 0x50, UINT32_MAX);
        }
        qtest_clock_set(to, qtest_clock_step(from, 137));
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        for (unsigned m = 0; m < 5; m++) {
            uint64_t b = CAN_NODE(m, 0);

            g_assert_cmphex(qtest_readl(to, b + 0x40) & 255, ==, 128);
            g_assert_cmphex(qtest_readl(to, b + 0x44) & 0x60, ==, 0x60);
            g_assert_cmphex(qtest_readl(to, b + 0x50) & (3U << 23), ==, 0);
            can_error_state_config(to, m, 0, true);
            can_status_send(to, m, 0, 0);
            g_assert_cmphex(qtest_readl(to, b + 0x40) & 255, ==, 127);
            g_assert_cmphex(qtest_readl(to, b + 0x44) & 0x60, ==, 0x40);
            g_assert_cmphex(qtest_readl(to, b + 0x50) & (3U << 23), ==, 1U << 23);
        }
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

static void can_clock_stop_prepare(QTestState *s, unsigned module,
                                   unsigned node, bool loop)
{
    uint64_t b = CAN_NODE(module, node), ram = CAN_RAM(module) + 0x2000;

    qtest_writel(s, b + 0x18, qtest_readl(s, b + 0x18) | 1);
    can_configure(s, module, node, loop);
    for (unsigned i = 0; i < 2; i++) {
        qtest_writel(s, ram + i * 72, (0x322U + i) << 18);
        qtest_writel(s, ram + i * 72 + 4, 8U << 16);
    }
    qtest_writel(s, b + 0xd0, 3);
    qtest_writeb(s, b + 0x18, qtest_readb(s, b + 0x18) | 0x10);
}

static void test_can_clock_stop(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t b = CAN_NODE(m, node);

            can_clock_stop_prepare(s, m, node, true);
            /* Writing the read-only CSA bit cannot bypass pending transfers. */
            qtest_writel(s, b + 0x18, qtest_readl(s, b + 0x18) | 8);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x10);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 3);
            qtest_writel(s, CAN_BASE(m), 1);
            qtest_clock_step(s, 100000);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x10);
            g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 0);
            qtest_writel(s, CAN_BASE(m), 0);
            qtest_clock_step(s, 3840);
            g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 1);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 2);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x10);
            qtest_clock_step(s, 3840);
            g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 3);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x19);
            qtest_writel(s, b + 0x18, qtest_readl(s, b + 0x18) & ~9U);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x19);
            qtest_writeb(s, b + 0x18, qtest_readb(s, b + 0x18) & ~0x10U);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 1);
            qtest_writeb(s, b + 0x18, qtest_readb(s, b + 0x18) & ~1U);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0);
            /* Withdraw a request before completion: transmission continues. */
            qtest_writel(s, b + 0xd0, 3);
            qtest_writel(s, b + 0x18, qtest_readl(s, b + 0x18) | 0x10);
            qtest_writel(s, b + 0x18, qtest_readl(s, b + 0x18) & ~0x10U);
            qtest_clock_step(s, 7680);
            g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 3);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0);
            can_clock_stop_prepare(s, m, node, false);
            qtest_clock_step(s, 3630); /* ID322/zero data: 121 nominal bits. */
            g_assert_cmphex(qtest_readl(s, b + 0x40) & 255, ==, 8);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 3);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x10);
            qtest_writel(s, b + 0xd4, 1);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 2);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x10);
            qtest_writel(s, b + 0xd4, 2);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x10);
            qtest_clock_step(s, 90); /* Three nominal idle bits before CSA. */
            g_assert_cmphex(qtest_readl(s, b + 0x18) & 0x19, ==, 0x19);
        }
        can_clock_stop_prepare(s, m, 0, true);
        qtest_writel(s, CAN_BASE(m) + 0xc, 1);
        qtest_writel(s, CAN_BASE(m) + 0x10, 1);
        qtest_clock_step(s, 40);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t b = CAN_NODE(m, node);

            g_assert_cmphex(qtest_readl(s, b + 0x18), ==, 1);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_can_clock_stop_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-stop-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    for (unsigned m = 0; m < 5; m++) {
        can_enable(from, m);
        can_clock_stop_prepare(from, m, 0, true);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1000));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 2629); /* One ns before actual EOF (3630). */
    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_NODE(m, 0);

        g_assert_cmphex(qtest_readl(to, b + 0xcc), ==, 3);
        g_assert_cmphex(qtest_readl(to, b + 0xd8), ==, 0);
        g_assert_cmphex(qtest_readl(to, b + 0x18) & 0x19, ==, 0x10);
    }
    qtest_clock_step(to, 1);
    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_NODE(m, 0);

        g_assert_cmphex(qtest_readl(to, b + 0xcc), ==, 2);
        g_assert_cmphex(qtest_readl(to, b + 0xd8), ==, 1);
        g_assert_cmphex(qtest_readl(to, b + 0x18) & 0x19, ==, 0x10);
    }
    qtest_clock_step(to, 3840);
    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_NODE(m, 0);

        g_assert_cmphex(qtest_readl(to, b + 0xcc), ==, 0);
        g_assert_cmphex(qtest_readl(to, b + 0xd8), ==, 3);
        g_assert_cmphex(qtest_readl(to, b + 0x18) & 0x19, ==, 0x19);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void can_module_configure(QTestState *s, unsigned module, unsigned node,
                                 bool internal, uint32_t mode)
{
    uint64_t b = CAN_NODE(module, node);

    qtest_writel(s, b + 0x18, qtest_readl(s, b + 0x18) | 1);
    qtest_writel(s, b + 0x18, 3);
    qtest_writel(s, b + 0x18, 0x303 | mode);
    if (mode & 0x80) {
        qtest_writel(s, b + 0x10, 0x10);
    }
    qtest_writel(s, b + 0x1c, 0);
    qtest_writel(s, b + 0x80, 0);
    qtest_writel(s, b + 0x84, 0);
    qtest_writel(s, b + 0xa0, 0x20400 + node * 0x400);
    qtest_writel(s, b + 0xbc, 7);
    qtest_writel(s, b + 0xc0, 0x12000 + node * 0x400);
    qtest_writel(s, b + 0xc8, 7);
    qtest_writel(s, b - 0xb4, internal ? 0x100 : 0);
    qtest_writel(s, b + 0x18, 0x300 | mode);
}

static void can_module_request(QTestState *s, unsigned module, unsigned node,
                               uint32_t id, bool fd)
{
    uint64_t ram = CAN_RAM(module) + 0x2000 + node * 0x400;
    uint8_t payload[64];

    for (unsigned i = 0; i < sizeof(payload); i++) {
        payload[i] = id ^ i;
    }
    qtest_writel(s, ram, id << 18);
    qtest_writel(s, ram + 4, fd ? 0x3f0000 : 0x80000);
    qtest_memwrite(s, ram + 8, payload, fd ? 64 : 8);
    qtest_writel(s, CAN_NODE(module, node) + 0xd0, 1);
}

static void can_lout_check_rx(QTestState *s, unsigned module, unsigned node,
                              unsigned slot, uint32_t id, bool fd)
{
    uint64_t address = CAN_RAM(module) + 0x400 + node * 0x400 + slot * 72;
    uint8_t received[64], expected[64];
    unsigned length = fd ? 64 : 8;

    g_assert_cmphex(qtest_readl(s, CAN_NODE(module, node) + 0xa4) & 127, ==, 1);
    g_assert_cmphex(qtest_readl(s, address), ==, id << 18);
    g_assert_cmphex(qtest_readl(s, address + 4) & 0x3f0000, ==,
                    fd ? 0x3f0000 : 0x80000);
    for (unsigned i = 0; i < length; i++) {
        expected[i] = id ^ i;
    }
    qtest_memread(s, address + 8, received, length);
    g_assert_cmpmem(received, length, expected, length);
    qtest_writel(s, CAN_NODE(module, node) + 0xa8, slot);
}

static void test_can_lout_local(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned internal = 0; internal < 4; internal++) {
            unsigned slots[4] = { 0 };
            unsigned external = (internal + 1) % 4;

            for (unsigned n = 0; n < 4; n++) {
                can_module_configure(s, m, n, n == internal, 0);
                qtest_writel(s, CAN_NODE(m, n) - 0xb4,
                             n == internal ? 0x100 : 0x200);
            }
            for (unsigned fd = 0; fd < 2; fd++) {
                for (unsigned direction = 0; direction < 2; direction++) {
                    unsigned sender = direction ? external : internal;
                    uint32_t id = 0x320 + m * 4 + sender;

                    can_module_request(s, m, sender, id, fd);
                    qtest_clock_step(s, 200000);
                    g_assert_cmphex(qtest_readl(s, CAN_NODE(m, sender) + 0xd8), ==, 1);
                    for (unsigned n = 0; n < 4; n++) {
                        if (n == sender) {
                            g_assert_cmphex(qtest_readl(s, CAN_NODE(m, n) + 0xa4) & 127, ==, 0);
                        } else {
                            can_lout_check_rx(s, m, n, slots[n], id, fd);
                            slots[n] ^= 1;
                        }
                    }
                }
            }
        }
        /* Connected ports cannot supply an ACK when every peer core is INIT. */
        can_module_configure(s, m, 0, true, 0x40);
        for (unsigned n = 1; n < 4; n++) {
            can_module_configure(s, m, n, false, 1);
            qtest_writel(s, CAN_NODE(m, n) - 0xb4, 0x200);
        }
        can_module_request(s, m, 0, 0x456, false);
        qtest_clock_step(s, 200000);
        g_assert_cmphex(qtest_readl(s, CAN_NODE(m, 0) + 0xd8), ==, 0);
        g_assert_cmphex(qtest_readl(s, CAN_NODE(m, 0) + 0xcc), ==, 0);
        /* A monitor receives through LOUT but still does not ACK. */
        can_module_configure(s, m, 1, false, 0x20);
        qtest_writel(s, CAN_NODE(m, 1) - 0xb4, 0x200);
        can_module_request(s, m, 0, 0x456, true);
        qtest_clock_step(s, 200000);
        g_assert_cmphex(qtest_readl(s, CAN_NODE(m, 0) + 0xd8), ==, 0);
        can_lout_check_rx(s, m, 1, 0, 0x456, true);
    }
    qtest_quit(s);
}

static void test_can_lout_mesh(void)
{
    QTestState *s = qtest_init("-machine tc4z,canbus=wire -object can-bus,id=wire "
                               "-global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned m = 0; m < 3; m++) {
        can_enable(s, m);
        can_module_configure(s, m, 0, m != 2, m == 0 ? 0x40 : 0);
        if (m < 2) {
            for (unsigned n = 1; n < 3; n++) {
                can_module_configure(s, m, n, false, 1);
                qtest_writel(s, CAN_NODE(m, n) - 0xb4, 0x200);
            }
        }
    }
    for (unsigned repeat = 0; repeat < 2; repeat++) {
        can_module_request(s, 0, 0, 0x456, true);
        qtest_clock_step(s, 200000);
        g_assert_cmphex(qtest_readl(s, CAN_NODE(0, 0) + 0xd8), ==, 1);
        g_assert_cmphex(qtest_readl(s, CAN_NODE(0, 0) + 0xa4) & 127, ==, 0);
        can_lout_check_rx(s, 1, 0, repeat, 0x456, true);
        can_lout_check_rx(s, 2, 0, repeat, 0x456, true);
        for (unsigned m = 0; m < 2; m++) {
            for (unsigned n = 1; n < 3; n++) {
                g_assert_true(qtest_readl(s, CAN_NODE(m, n) + 0x18) & 1);
                g_assert_cmphex(qtest_readl(s, CAN_NODE(m, n) + 0xa4) & 127, ==, 0);
            }
        }
    }
    /* Runtime disconnect isolates one module, while the external peer ACKs. */
    for (unsigned n = 1; n < 3; n++) {
        qtest_writel(s, CAN_NODE(1, n) - 0xb4, 0);
    }
    can_module_request(s, 0, 0, 0x457, false);
    qtest_clock_step(s, 200000);
    g_assert_cmphex(qtest_readl(s, CAN_NODE(1, 0) + 0xa4) & 127, ==, 0);
    can_lout_check_rx(s, 2, 0, 0, 0x457, false);
    for (unsigned n = 1; n < 3; n++) {
        qtest_writel(s, CAN_NODE(0, n) - 0xb4, 0);
    }
    can_module_request(s, 0, 0, 0x458, true);
    qtest_clock_step(s, 200000);
    g_assert_cmphex(qtest_readl(s, CAN_NODE(0, 0) + 0xd8), ==, 0);
    g_assert_cmphex(qtest_readl(s, CAN_NODE(2, 0) + 0xa4) & 127, ==, 0);
    qtest_quit(s);
}

static void test_can_lout_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    const char *args = "-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off";
    QTestState *from, *to;
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-lout-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    g_autofree char *incoming = g_strdup_printf("%s -incoming defer", args);

    if (legacy && !g_getenv("QTEST_QEMU_BINARY_CAN_OLD")) {
        g_test_skip("Set QTEST_QEMU_BINARY_CAN_OLD for pre-LOUT migration");
        g_rmdir(directory);
        return;
    }
    from = legacy ? tc4z_migration_source_init("QTEST_QEMU_BINARY_CAN_OLD", args, NULL, true) :
                    qtest_init(args);
    to = qtest_init(incoming);
    for (unsigned m = 0; m < 5; m++) {
        can_enable(from, m);
        can_module_configure(from, m, 0, true, 0);
        can_module_configure(from, m, 1, false, 0);
        qtest_writel(from, CAN_NODE(m, 1) - 0xb4, 0x200);
        can_module_request(from, m, 0, 0x450 + m, true);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1000));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 2839);
    for (unsigned m = 0; m < 5; m++) {
        g_assert_cmphex(qtest_readl(to, CAN_NODE(m, 0) + 0xcc), ==, 1);
        g_assert_cmphex(qtest_readl(to, CAN_NODE(m, 1) + 0xa4) & 127, ==, 0);
    }
    qtest_clock_step(to, 200000); /* Bound covers the actual FD frame. */
    for (unsigned m = 0; m < 5; m++) {
        g_assert_cmphex(qtest_readl(to, CAN_NODE(m, 0) + 0xd8), ==, 1);
        can_lout_check_rx(to, m, 1, 0, 0x450 + m, true);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_can_module_loopback(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned sender = 0; sender < 4; sender++) {
            unsigned excluded = (sender + 3) % 4;

            for (unsigned n = 0; n < 4; n++) {
                can_module_configure(s, m, n, n != excluded, 0);
            }
            for (unsigned fd = 0; fd < 2; fd++) {
                uint8_t payload[64], received[64];
                unsigned length = fd ? 64 : 8;
                uint32_t id = 0x320 + m * 4 + sender;

                for (unsigned i = 0; i < length; i++) {
                    payload[i] = id ^ i;
                }
                can_module_request(s, m, sender, id, fd);
                qtest_clock_step(s, 200000);
                g_assert_cmphex(qtest_readl(s, CAN_NODE(m, sender) + 0xd8), ==, 1);
                for (unsigned n = 0; n < 4; n++) {
                    uint64_t b = CAN_NODE(m, n);
                    bool received_frame = n != sender && n != excluded;

                    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==,
                                    received_frame ? 1 : 0);
                    if (received_frame) {
                        uint64_t slot = CAN_RAM(m) + 0x400 + n * 0x400 + fd * 72;

                        g_assert_cmphex(qtest_readl(s, slot), ==, id << 18);
                        g_assert_cmphex(qtest_readl(s, slot + 4) & 0x3f0000, ==,
                                        fd ? 0x3f0000 : 0x80000);
                        qtest_memread(s, slot + 8, received, length);
                        g_assert_cmpmem(received, length, payload, length);
                        g_assert_cmphex(qtest_readl(s, b + 0x50) & 1, ==, 1);
                        qtest_writel(s, b + 0xa8, fd);
                        qtest_writel(s, b + 0x50, UINT32_MAX);
                    }
                }
            }
        }
        /* A filtered frame is ACKed; monitoring and disconnected test RX are not. */
        for (unsigned n = 2; n < 4; n++) {
            qtest_writel(s, CAN_NODE(m, n) + 0x18, 0x301);
        }
        for (unsigned mode = 0; mode < 4; mode++) {
            uint64_t tx = CAN_NODE(m, 0), rx = CAN_NODE(m, 1);
            uint32_t peer_mode = mode == 1 ? 0x20 : mode >= 2 ? 0x80 : 0;

            can_module_configure(s, m, 0, true, 0x40); /* One attempt (DAR). */
            can_module_configure(s, m, 1, true, peer_mode | (mode == 3 ? 0x20 : 0));
            if (mode == 0) {
                qtest_writel(s, rx + 0x18, 0x301);
                qtest_writel(s, rx + 0x18, 0x303);
                qtest_writel(s, rx + 0x80, 0x2a);
                qtest_writel(s, rx + 0x18, 0x300);
            }
            can_module_request(s, m, 0, 0x321, true);
            qtest_clock_step(s, 200000);
            g_assert_cmphex(qtest_readl(s, tx + 0xd8), ==, mode == 0 ? 1 : 0);
            g_assert_cmphex(qtest_readl(s, tx + 0xcc), ==, 0);
            g_assert_cmphex(qtest_readl(s, rx + 0xa4) & 127, ==, mode == 1 ? 1 : 0);
        }
        /* M_CAN external test loop emits onto the selected internal module bus. */
        for (unsigned monitor = 0; monitor < 2; monitor++) {
            can_module_configure(s, m, 0, true, 0x80 | (monitor ? 0x20 : 0));
            can_module_configure(s, m, 1, true, 0);
            can_module_request(s, m, 0, 0x321, false);
            qtest_clock_step(s, 200000);
            g_assert_cmphex(qtest_readl(s, CAN_NODE(m, 0) + 0xd8), ==, 1);
            g_assert_cmphex(qtest_readl(s, CAN_NODE(m, 0) + 0xa4) & 127, ==, 1);
            g_assert_cmphex(qtest_readl(s, CAN_NODE(m, 1) + 0xa4) & 127, ==, !monitor);
        }
        qtest_writel(s, CAN_BASE(m) + 0xc, 1);
        qtest_writel(s, CAN_BASE(m) + 0x10, 1);
        qtest_clock_step(s, 40);
        for (unsigned n = 0; n < 4; n++) {
            g_assert_cmphex(qtest_readl(s, CAN_NODE(m, n) - 0xb4), ==, 0);
        }
    }
    qtest_quit(s);
}

#ifndef _WIN32
static void test_can_module_loopback_stream(void)
{
    int fd;
    QTestState *s = can_stream_start(&fd);
    uint8_t record[76] = { 'C', 'A', 'N', '1' };
    uint64_t n0 = CAN_NODE(0, 0), n1 = CAN_NODE(0, 1), n2 = CAN_NODE(0, 2);
    unsigned host_frames = 0;

    can_module_configure(s, 0, 0, true, 0);
    can_module_configure(s, 0, 1, true, 0);
    can_module_configure(s, 0, 2, false, 0);
    can_module_request(s, 0, 0, 0x321, true);
    qtest_clock_step(s, 200000);
    g_assert_cmphex(qtest_readl(s, n0 + 0xd8), ==, 1);
    g_assert_cmphex(qtest_readl(s, n1 + 0xa4) & 127, ==, 1);
    g_assert_cmphex(qtest_readl(s, n2 + 0xa4) & 127, ==, 0);
    g_assert_cmpuint(can_stream_stat(s, "tx-frames"), ==, 0);
    stl_be_p(record + 4, 0x322);
    record[8] = 8;
    record[12] = 0x5a;
    g_assert_cmpint(send(fd, record, sizeof(record), 0), ==, sizeof(record));
    can_stream_wait_rx(s, ++host_frames);
    g_assert_cmphex(qtest_readl(s, n0 + 0xa4) & 127, ==, 0);
    g_assert_cmphex(qtest_readl(s, n1 + 0xa4) & 127, ==, 1);
    g_assert_cmphex(qtest_readl(s, n2 + 0xa4) & 127, ==, 1);
    g_assert_cmphex(qtest_readl(s, CAN_RAM(0) + 0xc08) & 255, ==, 0x5a);
    qtest_writel(s, n1 + 0xa8, 0);
    qtest_writel(s, n1 - 0xb4, 0); /* Select the external bus without reconfiguring. */
    g_assert_cmpint(send(fd, record, sizeof(record), 0), ==, sizeof(record));
    can_stream_wait_rx(s, ++host_frames);
    g_assert_cmphex(qtest_readl(s, n0 + 0xa4) & 127, ==, 0);
    g_assert_cmphex(qtest_readl(s, n1 + 0xa4) & 127, ==, 1);
    for (unsigned monitor = 0; monitor < 2; monitor++) {
        uint32_t mode = 0x80 | (monitor ? 0x20 : 0);

        can_module_configure(s, 0, 1, false, mode);
        g_assert_cmpint(send(fd, record, sizeof(record), 0), ==, sizeof(record));
        can_stream_wait_rx(s, ++host_frames);
        g_assert_cmphex(qtest_readl(s, n1 + 0xa4) & 127, ==, 0);
        can_module_request(s, 0, 1, 0x321, false);
        qtest_clock_step(s, 200000);
        g_assert_cmphex(qtest_readl(s, n1 + 0xd8), ==, 1);
        g_assert_cmphex(qtest_readl(s, n1 + 0xa4) & 127, ==, 1);
        g_assert_cmpuint(can_stream_stat(s, "tx-frames"), ==, 1);
        if (!monitor) {
            GPollFD pfd = { .fd = fd, .events = G_IO_IN };

            g_assert_cmpint(g_poll(&pfd, 1, 2000), ==, 1);
            g_assert_cmpint(recv(fd, record, sizeof(record), MSG_WAITALL), ==, sizeof(record));
            g_assert_cmphex(ldl_be_p(record + 4), ==, 0x321);
        }
    }
    close(fd);
    qtest_quit(s);
}
#endif

static void test_can_module_loopback_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-can-module-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    for (unsigned m = 0; m < 5; m++) {
        can_enable(from, m);
        for (unsigned n = 0; n < 4; n++) {
            can_module_configure(from, m, n, true, 0);
        }
        can_module_request(from, m, m % 4, 0x321 + m, true);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1000));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 2839);
    for (unsigned m = 0; m < 5; m++) {
        g_assert_cmphex(qtest_readl(to, CAN_NODE(m, m % 4) + 0xcc), ==, 1);
        for (unsigned n = 0; n < 4; n++) {
            g_assert_cmphex(qtest_readl(to, CAN_NODE(m, n) - 0xb4), ==, 0x100);
            g_assert_cmphex(qtest_readl(to, CAN_NODE(m, n) + 0xa4) & 127, ==, 0);
        }
    }
    qtest_clock_step(to, 200000); /* Bound covers the actual FD frame. */
    for (unsigned m = 0; m < 5; m++) {
        g_assert_cmphex(qtest_readl(to, CAN_NODE(m, m % 4) + 0xd8), ==, 1);
        for (unsigned n = 0; n < 4; n++) {
            bool peer = n != m % 4;

            g_assert_cmphex(qtest_readl(to, CAN_NODE(m, n) + 0xa4) & 127, ==, peer);
            if (peer) {
                g_assert_cmphex(qtest_readl(to, CAN_RAM(m) + 0x400 + n * 0x400),
                                ==, (0x321 + m) << 18);
            }
        }
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_can_control(void)
{
    QTestState *s = qtest_init("-machine tc4z "
        "-global tc4z-soc.watchdog-boot-firmware=off");
    for (unsigned m = 0; m < 5; m++) {
        uint64_t b = CAN_BASE(m);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_cmphex(qtest_readl(s, b + 8), ==, 0x00b8c004);
        qtest_writel(s, b + 8, 0);
        g_assert_cmphex(qtest_readl(s, b + 8), ==, 0x00b8c004);
        for (unsigned n = 0; n < 4; n++) {
            g_assert_cmphex(qtest_readl(s, CAN_NODE(m, n)), ==, 0x33081114);
            g_assert_cmphex(qtest_readl(s, CAN_NODE(m, n) + 4), ==, 0x87654321);
            g_assert_cmphex(qtest_readl(s, CAN_NODE(m, n) + 0x18), ==, 1);
        }
        qtest_writel(s, CAN_RAM(m) + (m ? 0x4ffc : 0x8ffc), 0x12345678);
        g_assert_cmphex(qtest_readl(s, CAN_RAM(m) + (m ? 0x4ffc : 0x8ffc)),
                        ==, 0x12345678);
        qtest_writel(s, b + 0x70, 0xff); /* Protected clock selection. */
        g_assert_cmphex(qtest_readl(s, b + 0x70), ==, 0);
        can_enable(s, m);
        qtest_writel(s, b + 0x70, 0xc00000ff);
        qtest_writel(s, b + 0x70, 0xe00000ff);
        g_assert_cmphex(qtest_readl(s, b + 0x70) & 0x10000000, !=, 0);
        qtest_clock_step(s, 1000000);
        g_assert_cmphex(qtest_readl(s, b + 0x70) & 0x10000000, ==, 0);
        g_assert_cmphex(qtest_readl(s, CAN_RAM(m) + (m ? 0x4ffc : 0x8ffc)),
                        ==, 0);
        qtest_writel(s, b + 0x10, 1);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
        qtest_writel(s, b + 0xc, 1);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0xc) & 1, ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x10), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x70), ==, 0);
        qtest_writel(s, b + 0x10, 0x80000000);
        g_assert_cmphex(qtest_readl(s, b + 0x14), ==, 0);
    }
    qtest_quit(s);
}

static void test_can_loopback(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);
    uint8_t data[64], received[64];
    for (unsigned i = 0; i < 64; i++) {
        data[i] = 0xa5 ^ i;
    }
    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    /* Configuration writes after INIT has cleared have no effect. */
    qtest_writel(s, b + 0xc8, 0);
    g_assert_cmphex(qtest_readl(s, b + 0xc8), ==, 7);
    for (unsigned round = 0; round < 10; round++) {
        uint32_t info = (0x5aU << 24) | 0xbf0000;
        unsigned slot = round % 2;
        can_send(s, 0, 0x321U << 18, info, data, sizeof(data));
        g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 1);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 1);
        g_assert_cmphex(qtest_readl(s, ram + 0x400 + slot * 72), ==,
                        0x321U << 18);
        g_assert_cmphex(qtest_readl(s, ram + 0x404 + slot * 72), ==, 0x3f0000);
        qtest_memread(s, ram + 0x408 + slot * 72, received, sizeof(received));
        g_assert_cmpmem(received, sizeof(received), data, sizeof(data));
        g_assert_cmphex(qtest_readl(s, b + 0xf4) & 63, ==, 1);
        g_assert_cmphex(qtest_readl(s, ram + 0x3004 + slot * 8), ==,
                        0x5a7f0000);
        qtest_writel(s, b + 0xa8, slot);
        qtest_writel(s, b + 0xf8, slot);
        g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 0);
        qtest_writel(s, b + 0x50, UINT32_MAX);
    }
    /* Rejected and remote frames must not consume receive FIFO entries. */
    can_send(s, 0, 0x320U << 18, 8U << 16, data, 8);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 0);
    can_send(s, 0, (0x321U << 18) | (1U << 29), 8U << 16, data, 8);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 0);
    qtest_quit(s);
}

static void test_can_shared_interrupt(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = CAN_NODE(0, 0), src = 0xf4432c10;
    const uint32_t srr = 1U << 24, ack = (1U << 25) | (1U << 28);
    const uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    /* Watermark, full and lost all route to SRC0. Keep watermark set
     * while acknowledging SRC, then a distinct full event must reassert it.
     */
    qtest_writel(s, b + 0x54, 0xe);
    can_send(s, 0, 0x321U << 18, 8U << 16, data, sizeof(data));
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, src) & srr, ==, srr);
    qtest_writel(s, src, ack);
    qtest_writel(s, b + 0x54, 0xe); /* Same IE value is not a new event. */
    g_assert_cmphex(qtest_readl(s, src) & (srr | (1U << 27)), ==, 0);
    can_send(s, 0, 0x321U << 18, 8U << 16, data, sizeof(data));
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 2);
    g_assert_cmphex(qtest_readl(s, src) & srr, ==, srr);
    qtest_writel(s, src, ack);
    can_send(s, 0, 0x321U << 18, 8U << 16, data, sizeof(data));
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, src) & srr, ==, srr);

    /* Drain, clear only watermark/full, retain the alert on the shared
     * line; new RX must still interrupt. Enabling an already set flag also
     * requests service, as specified by the note below UM Fig. 368.
     */
    qtest_writel(s, b + 0xa8, 1);
    qtest_writel(s, b + 0x50, 6);
    qtest_writel(s, src, ack);
    can_send(s, 0, 0x321U << 18, 8U << 16, data, sizeof(data));
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, src) & srr, ==, srr);
    qtest_writel(s, b + 0x54, 8);
    qtest_writel(s, src, ack);
    qtest_writel(s, b + 0x54, 0xe);
    g_assert_cmphex(qtest_readl(s, src) & srr, ==, srr);
    qtest_quit(s);
}

static void test_can_filters_overflow(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);
    uint8_t data[] = { 0x11, 0x22, 0x33, 0x44, 5, 6, 7, 8 };
    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    for (unsigned i = 0; i < 3; i++) {
        data[0] = i;
        can_send(s, 0, 0x321U << 18, 8U << 16, data, 8);
        qtest_clock_step(s, 100000);
    }
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 2);
    g_assert_cmphex(qtest_readl(s, b + 0x50) & 15, ==, 15);
    g_assert_cmphex(qtest_readl(s, ram + 0x408) & 255, ==, 0);
    qtest_writel(s, b + 0xa8, 1); /* Acknowledge both occupied entries. */
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 0);
    qtest_writel(s, b + 0x18, 0x3a1);
    qtest_writel(s, b + 0x18, 0x3a3);
    qtest_writel(s, b + 0xa0, 0x80020400); /* Overwrite oldest entry. */
    qtest_writel(s, b + 0x88, 0x10200);
    qtest_writel(s, ram + 0x200, (7U << 29) | 0x1abcde);
    qtest_writel(s, ram + 0x204, 4); /* Extended ID -> dedicated buffer 4. */
    qtest_writel(s, b + 0x18, 0x3a0);
    for (unsigned i = 0; i < 3; i++) {
        data[0] = i + 10;
        can_send(s, 0, 0x321U << 18, 8U << 16, data, 8);
        qtest_clock_step(s, 100000);
    }
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 0x3f7f, ==, 0x102);
    g_assert_cmphex(qtest_readl(s, ram + 0x408) & 255, ==, 12);
    can_send(s, 0, (1U << 30) | 0x1abcde, 8U << 16, data, 8);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0x98), ==, 16);
    g_assert_cmphex(qtest_readl(s, ram + 0x1000 + 4 * 72), ==,
                    (1U << 30) | 0x1abcde);
    g_assert_cmphex(qtest_readl(s, ram + 0x1008 + 4 * 72) & 255, ==, 12);
    data[0] = 0x99;
    can_send(s, 0, (1U << 30) | 0x1abcde, 8U << 16, data, 8);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, ram + 0x1008 + 4 * 72) & 255, ==, 12);
    qtest_writeb(s, b + 0x98, 16);
    can_send(s, 0, (1U << 30) | 0x1abcde, 8U << 16, data, 8);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, ram + 0x1008 + 4 * 72) & 255, ==, 0x99);
    qtest_quit(s);
}

static void test_can_node_contract_matrix(void)
{
    QTestState *s = qtest_init(
        "-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned node = 0; node < 4; node++) {
            can_module_configure(s, m, node, true, 0);
            qtest_writel(s, CAN_NODE(m, node) + 0xe0, 1);
            qtest_writel(s, CAN_NODE(m, node) + 0xe4, 1);
        }
        for (unsigned node = 0; node < 4; node++) {
            unsigned peer = (node + 1) % 4;
            uint64_t b = CAN_NODE(m, node), rx = CAN_NODE(m, peer);
            uint32_t id = 0x320 + m * 4 + node;

            for (unsigned other = 0; other < 4; other++) {
                qtest_writel(s, CAN_NODE(m, other) + 0xa8, 1);
                qtest_writel(s, CAN_NODE(m, other) + 0x50, UINT32_MAX);
            }

            /* Normal completion, TX interrupt and peer delivery. */
            can_module_request(s, m, node, id, false);
            qtest_clock_step(s, 100000);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0xd8) & 1, ==, 1);
            g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 9), ==, 1U << 9);
            can_lout_check_rx(s, m, peer, 0, id, false);

            /*
             * Cancellation may complete only after an already-started frame.
             * In both cases the pending bit must clear and TCF must callback.
             */
            for (unsigned other = 0; other < 4; other++) {
                qtest_writel(s, CAN_NODE(m, other) + 0xa8, 1);
                qtest_writel(s, CAN_NODE(m, other) + 0x50, UINT32_MAX);
            }
            can_module_request(s, m, node, id + 0x20, false);
            qtest_writel(s, b + 0xd4, 1);
            qtest_clock_step(s, 100000);
            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 10), ==,
                            1U << 10);

            /*
             * The configured receive FIFO has two entries. Three accepted
             * frames must expose full and lost status on the selected peer.
             */
            for (unsigned other = 0; other < 4; other++) {
                qtest_writel(s, CAN_NODE(m, other) + 0xa8, 1);
                qtest_writel(s, CAN_NODE(m, other) + 0x50, UINT32_MAX);
            }
            for (unsigned frame = 0; frame < 3; frame++) {
                can_module_request(s, m, node, id + 0x40 + frame, false);
                qtest_clock_step(s, 100000);
            }
            g_assert_cmphex(qtest_readl(s, rx + 0xa4) & 127, ==, 2);
            g_assert_cmphex(qtest_readl(s, rx + 0x50) & 0xd, ==, 0xd);
        }

        qtest_writel(s, CAN_BASE(m) + 0xc, 1);
        qtest_writel(s, CAN_BASE(m) + 0x10, 1);
        qtest_clock_step(s, 40);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t b = CAN_NODE(m, node);

            g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0xdc), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0xa4), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_can_errors(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = CAN_NODE(0, 0);
    uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    can_enable(s, 0);
    can_configure(s, 0, 0, false);
    can_send(s, 0, 0x321U << 18, 8U << 16, data, 8);
    qtest_writel(s, CAN_BASE(0), 1);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 1);
    uint32_t perclk = qtest_readl(s, 0xF0064420);
    uint32_t sysclk = qtest_readl(s, 0xF0064414);
    qtest_writel(s, 0xF0064420, perclk & ~0x3fU);
    qtest_writel(s, CAN_BASE(0), 0);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0);
    qtest_writel(s, 0xF0064414, sysclk & ~0xf0000U);
    qtest_writel(s, 0xF0064420, (perclk & ~0x3fU) | 0x20);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0x50), ==, 0);
    /* Direct oscillator selection runs even when MCANDIV is zero. */
    qtest_writel(s, 0xF0064414, sysclk);
    qtest_clock_step(s, 100000);
    /* An unconnected bus must not falsely report a successful transmission. */
    g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x44) & 7, ==, 3);
    g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 27), !=, 0);
    qtest_writel(s, b + 0xd4, 1);
    /* An already-started retry must finish before cancellation is reported. */
    for (unsigned i = 0; i < 100 && qtest_readl(s, b + 0xcc); i++) {
        qtest_clock_step(s, 1000);
    }
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0xdc), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 10), !=, 0);
    qtest_writel(s, b + 0x18, 0x301);
    qtest_writel(s, b + 0x18, 0x303);
    qtest_writel(s, b + 0xc0, 0x1fffc); /* Outside the module's physical RAM. */
    qtest_writel(s, b + 0x18, 0x300);
    qtest_writel(s, b + 0x50, UINT32_MAX);
    qtest_writel(s, b + 0xd0, 1);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 17), !=, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x18) & 1, ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 0);
    qtest_quit(s);
}

static void test_can_tx_order(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    uint64_t b = CAN_NODE(0, 0), ram = CAN_RAM(0);
    uint32_t ids[] = { 0x321, 0x300, 0x310 };
    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    for (unsigned queue = 0; queue < 2; queue++) {
        qtest_writel(s, b + 0x18, 0x3a1);
        qtest_writel(s, b + 0x18, 0x3a3);
        qtest_writel(s, b + 0x80, 0);
        qtest_writel(s, b + 0x84, 0);
        qtest_writel(s, b + 0xa0, 0x40400);
        qtest_writel(s, b + 0xc0, (queue << 30) | 0x03002000);
        qtest_writel(s, b + 0x18, 0x3a0);
        for (unsigned i = 0; i < 3; i++) {
            qtest_writel(s, ram + 0x2000 + i * 72, ids[i] << 18);
            qtest_writel(s, ram + 0x2004 + i * 72, 0);
        }
        qtest_writel(s, b + 0xd0, 7);
        g_assert_cmphex(qtest_readl(s, b + 0xc4) & 0x20003f, ==, 0x200000);
        for (unsigned i = 0; i < 3; i++) {
            /* Selection/intermission are device events too. Wait for this
             * reception, preserving the exact FIFO/priority ordering checks. */
            for (unsigned event = 0; event < 128 &&
                 (qtest_readl(s, b + 0xa4) & 127) < i + 1; event++) {
                qtest_clock_step_next(s);
            }
            g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, i + 1);
            unsigned expected = queue ? (i + 1) % 3 : i;
            g_assert_cmphex(qtest_readl(s, ram + 0x400 + i * 72), ==,
                            ids[expected] << 18);
            g_assert_cmphex(qtest_readl(s, b + 0xc4) & 63, ==, i + 1);
        }
        g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 7);
        g_assert_cmphex(qtest_readl(s, b + 0x50) & (1U << 11), !=, 0);
    }
    qtest_quit(s);
}

static void test_can_bus_irq(void)
{
    QTestState *s = qtest_init("-object can-bus,id=can0 -machine tc4z,canbus=can0");
    uint64_t tx = CAN_NODE(0, 0), rx = CAN_NODE(1, 0);
    uint64_t src = 0xF4432C50 + 7 * 4;
    uint8_t data[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    can_enable(s, 0);
    can_enable(s, 1);
    can_configure(s, 0, 0, false);
    can_configure(s, 1, 0, false);
    qtest_writel(s, rx - 0x100 + 0x30, 7U << 16); /* RF0N -> CAN1 INT7. */
    qtest_writel(s, src, (1U << 10) | 49);
    qtest_writel(s, rx + 0x54, 1);
    can_send(s, 0, 0x321U << 18, 8U << 16, data, 8);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, tx + 0xd8), ==, 1);
    g_assert_cmphex(qtest_readl(s, tx + 0xa4) & 127, ==, 0);
    g_assert_cmphex(qtest_readl(s, rx + 0xa4) & 127, ==, 1);
    g_assert_cmphex(qtest_readl(s, CAN_RAM(1) + 0x408), ==, 0x04030201);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), !=, 0);
    g_assert_cmphex(qtest_readl(s, rx - 0x100 + 0x28) & 16, ==, 16);
    qtest_writeb(s, rx + 0x50, 1);
    qtest_writel(s, src, (1U << 25) | (1U << 10) | 49);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, src) & (1U << 24), ==, 0);
    qtest_quit(s);
}

static void test_can_node_buses(void)
{
    /* This peripheral-only test advances time without firmware servicing WDT. */
    GString *args = g_string_new("-global tc4z-soc.watchdog-boot-firmware=off "
                                "-object can-bus,id=fallback ");
    const uint8_t data[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    QTestState *s;

    for (unsigned i = 0; i < 10; i++) {
        g_string_append_printf(args, "-object can-bus,id=wire%u ", i);
    }
    g_string_append(args, "-machine tc4z,canbus=fallback");
    for (unsigned i = 0; i < 20; i++) {
        g_string_append_printf(args, ",canbus%u=wire%u", i, i % 10);
    }
    s = qtest_init(args->str);
    g_string_free(args, true);
    for (unsigned m = 0; m < 5; m++) {
        can_enable(s, m);
        for (unsigned n = 0; n < 4; n++) {
            can_configure(s, m, n, false);
        }
    }
    for (unsigned i = 0; i < 20; i++) {
        unsigned m = i / 4, n = i % 4, peer = (i + 10) % 20;
        uint64_t ram = CAN_RAM(m) + 0x2000;
        unsigned get = (qtest_readl(s, CAN_NODE(peer / 4, peer % 4) + 0xa4) >> 8) & 63;
        qtest_writel(s, ram, 0x321U << 18);
        qtest_writel(s, ram + 4, 8U << 16);
        qtest_memwrite(s, ram + 8, data, sizeof(data));
        qtest_writel(s, CAN_NODE(m, n) + 0xd0, 1);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, CAN_NODE(m, n) + 0xd8), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0xf0060104), ==, 4);
        g_assert_cmphex(qtest_readl(s, 0xf00600fc), ==, 0);
        /* Every explicit link overrides the global bus, without cross-talk. */
        for (unsigned j = 0; j < 20; j++) {
            g_assert_cmphex(qtest_readl(s, CAN_NODE(j / 4, j % 4) + 0xa4) & 127,
                            ==, j == peer ? 1 : 0);
        }
        g_assert_cmphex(qtest_readl(s, CAN_RAM(peer / 4) + 0x408 + get * 72),
                        ==, 0x04030201);
        qtest_writel(s, CAN_NODE(peer / 4, peer % 4) + 0xa8, get);
    }
    qtest_quit(s);
}

static const struct { unsigned n, pads; } port_test_banks[] = {
    {0, 16}, {1, 16}, {2, 16}, {3, 16}, {4, 10}, {10, 16},
    {13, 16}, {14, 16}, {15, 16}, {16, 15}, {20, 15}, {21, 8},
    {22, 12}, {23, 8}, {25, 2}, {30, 16}, {31, 8}, {32, 8},
    {33, 16}, {34, 6}, {35, 6}, {40, 15},
};

#define PORT_BASE(n) (0xf003a000ULL + (n) * 0x400)

static void test_port_digital(void)
{
    QTestState *s = qtest_init("-machine tc4z");
    MemTxAttrs debug = { .requester_id = 28 };

    for (unsigned n = 0; n < ARRAY_SIZE(port_test_banks); n++) {
        uint64_t b = PORT_BASE(port_test_banks[n].n), value;
        unsigned pads = port_test_banks[n].pads, pins = (1u << pads) - 1;

        g_assert_cmphex(qtest_readl(s, b), ==, 0x00c8c000);
        qtest_writel(s, b + 0x20, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, pins);
        g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0); /* Input != latch. */
        qtest_writel(s, b + 0x20, 0);
        for (unsigned p = 0; p < pads; p++) {
            uint64_t gpio = b + 0x300 + p * 16;
            uint32_t bit = 1u << p;

            qtest_writel(s, gpio, 1); /* OUT is read-only. */
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0);
            qtest_writeb(s, gpio, 4);
            g_assert_cmphex(qtest_readl(s, gpio), ==, 1);
            qtest_writel(s, gpio + 4, 1);
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0x101);
            qtest_writeb(s, gpio, 12); /* SET+CLR toggles. */
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0);
            qtest_writel(s, b + 0x3c, bit | (bit << 16));
            g_assert_cmphex(qtest_readl(s, b + 0x24), ==, bit);
            qtest_writew(s, b + 0x40 + 2, bit); /* OMCR's upper half. */
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0);
            qtest_writew(s, b + 0x44, bit);
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0x101);
            qtest_writel(s, gpio, 8);
        }
        /* Byte OUT stores affect only addressed pads, not other lanes. */
        qtest_writel(s, b + 0x20, pins);
        qtest_writeb(s, b + 0x20, 0x55);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, pins & 0xff55);
        for (unsigned r = 0x3c; r <= 0x44; r += 4) {
            g_assert_cmphex(qtest_readl(s, b + r), ==, 0);
        }
        g_assert_cmphex(qtest_read_attrs(s, b + 0x298, 4, debug, &value),
                        ==, MEMTX_ERROR);
        if (pads < 16) {
            g_assert_cmphex(qtest_read_attrs(s, b + 0x300 + pads * 16,
                                            4, debug, &value), ==, MEMTX_ERROR);
        }
    }
    qtest_quit(s);
}

static void test_port_levels(void)
{
    for (unsigned enable_view = 0; enable_view < 2; enable_view++) {
        QTestState *s = qtest_init("-machine tc4z");
        const char *path = "/machine/soc/port33";
        uint64_t b = PORT_BASE(33);

        qtest_irq_intercept_out_named(s, path, enable_view ? "output-enable" : "out");
        for (unsigned p = 0; p < 16; p++) {
            uint64_t gpio = b + 0x300 + p * 16;

            qtest_writel(s, gpio + 4, 0x20); /* Floating input pull-up. */
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0x100);
            g_assert_cmpint(qtest_get_irq(s, p), ==, !enable_view);
            qtest_set_irq_in(s, path, "pin", p, 0);
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0);
            qtest_set_irq_in(s, path, "pin", p, -1);
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0x100);
            qtest_writel(s, gpio + 4, 0x50); /* Only low two MODE bits input. */
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0);
            qtest_set_irq_in(s, path, "pin", p, 1);
            qtest_writel(s, gpio + 4, 3); /* Open drain low drives. */
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0);
            g_assert_cmpint(qtest_get_irq(s, p), ==, enable_view);
            qtest_writel(s, gpio, 4); /* Open drain high releases. */
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0x101);
            g_assert_cmpint(qtest_get_irq(s, p), ==, !enable_view);
            qtest_set_irq_in(s, path, "pin", p, 0);
            g_assert_cmphex(qtest_readl(s, gpio), ==, 1);
            qtest_writel(s, gpio + 4, 1); /* Push pull drives high. */
            g_assert_cmphex(qtest_readl(s, gpio), ==, 0x101);
            g_assert_true(qtest_get_irq(s, p));
            qtest_writel(s, b + 0x2c, 1u << p);
            g_assert_cmphex(qtest_readl(s, gpio), ==, 1); /* Disconnected. */
            g_assert_false(qtest_get_irq(s, p));
            qtest_writel(s, b + 0x2c, 0);
            for (unsigned alt = 1; alt < 16; alt++) {
                qtest_writel(s, gpio + 4, 1 | (alt << 4));
                qtest_set_irq_in(s, path, "alt", p * 15 + alt - 1, 0);
                g_assert_cmphex(qtest_readl(s, gpio), ==, 1);
                qtest_set_irq_in(s, path, "alt", p * 15 + alt - 1, 1);
                g_assert_cmphex(qtest_readl(s, gpio), ==, 0x101);
            }
            qtest_writel(s, gpio + 4, 0);
        }
        qtest_quit(s);
    }
}

static void port_alarm_clear(QTestState *s)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        qtest_writel(s, SMU_SAFE(unit), 5);
        qtest_writel(s, SMU_GROUP(unit, 12) + 0x18, 1u << 16);
    }
}

static void test_port_access(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs cpu3 = { .requester_id = 6, .pid = 0xb9 };
    uint64_t value;

    qtest_writel(s, SMU_SAFE(0), 0);
    qtest_writel(s, SMU_SAFE(1), 0);
    for (unsigned n = 0; n < ARRAY_SIZE(port_test_banks); n++) {
        uint64_t b = PORT_BASE(port_test_banks[n].n);

        qtest_writel(s, b + 0x318, 1); /* Pin1 belongs to a different group. */
        qtest_writel(s, b + 0x90, 0x10000043); /* Group0 allows CPU3. */
        qtest_writel(s, b + 0x20, 2);
        port_alarm_clear(s);
        /* A common write partially succeeds, raising an alarm, no bus error. */
        g_assert_cmphex(qtest_write_attrs(s, b + 0x20, 4, cpu3, 1), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 3);
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 12) + 0x18), ==, 1u << 16);
        port_alarm_clear(s);
        /* Zero bits in modification registers do not attempt denied writes. */
        g_assert_cmphex(qtest_write_attrs(s, b + 0x3c, 4, cpu3, 1u << 16), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 2);
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 12) + 0x18), ==, 0);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x310, 1, cpu3, 8), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 2);
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(0, 12) + 0x18), ==, 1u << 16);
        qtest_writel(s, b + 0xb8, UINT32_MAX & ~(1u << 6));
        g_assert_cmphex(qtest_read_attrs(s, b + 0x20, 4, cpu3, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x310, 4, cpu3, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0);
        g_assert_cmphex(qtest_read_attrs(s, b, 4, cpu3, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x00c8c000); /* ID always readable. */
        for (unsigned g = 0; g < 8; g++) {
            uint64_t a = b + 0x90 + g * 0x20;

            qtest_writel(s, b + 0x308, g);
            qtest_writel(s, a, 0x10000043);
            for (unsigned field = 0; field < 3; field++) {
                uint64_t denied = a + (field == 0 ? 0 : field == 1 ? 0x10 : 0x14);
                uint32_t original = qtest_readl(s, denied);
                uint32_t bit = 1u << (field == 0 ? 6 : field == 1 ? 17 : 19);

                qtest_writel(s, b + 0x300, 8);
                qtest_writel(s, denied, original & ~bit);
                g_assert_cmphex(qtest_write_attrs(s, b + 0x300, 4, cpu3, 4), ==, MEMTX_OK);
                g_assert_cmphex(qtest_readl(s, b + 0x300) & 1, ==, 0);
                qtest_writel(s, denied, original);
                g_assert_cmphex(qtest_write_attrs(s, b + 0x300, 4, cpu3, 4), ==, MEMTX_OK);
                g_assert_cmphex(qtest_readl(s, b + 0x300) & 1, ==, 1);
            }
        }
    }
    /* Exercise TAG32..39 through WRB independently of WRA. */
    for (unsigned tag = 32; tag < 40; tag++) {
        uint64_t b = PORT_BASE(0), a = b + 0x90 + 7 * 0x20;
        MemTxAttrs dma = { .requester_id = tag };

        qtest_writel(s, b + 0x300, 8);
        qtest_writel(s, a + 4, 1u << (tag - 32));
        g_assert_cmphex(qtest_write_attrs(s, b + 0x300, 4, dma, 4), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, b + 0x300) & 1, ==, 1);
    }
    qtest_quit(s);
}

static void test_port_reset_prot(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs debug = { .requester_id = 28 }, user = { .requester_id = 28, .user = 1 };
    uint64_t value;

    for (unsigned n = 0; n < ARRAY_SIZE(port_test_banks); n++) {
        uint64_t b = PORT_BASE(port_test_banks[n].n);
        g_autofree char *path = g_strdup_printf("/machine/soc/port%02u", port_test_banks[n].n);

        qtest_writel(s, b + 0x308, 7);
        qtest_writel(s, b + 0x18c, 0xdc00000c); /* TAG28, E locked. */
        g_assert_cmphex(qtest_write_attrs(s, b + 0x304, 4, debug, 1), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x300, 4, user, 4), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, b + 0x300), ==, 1); /* GPIO not E/SV. */
        qtest_writel(s, b + 0x18c, 9);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x304, 4, user, 1), ==, MEMTX_ERROR);
        qtest_writeb(s, b + 0x304, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x300), ==, 0x101);
        qtest_writel(s, b + 0x2c, 2);
        qtest_writel(s, b + 0x34, 2);
        qtest_writel(s, b + 0x30, 0xdc00000c);
        g_assert_cmphex(qtest_read_attrs(s, b + 4, 4, debug, &value), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x308, 4, debug, 0), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x90, 4, debug, 0), ==, MEMTX_ERROR);
        qtest_writeb(s, b + 0x30, 9);
        qtest_writel(s, b + 4, 0x201);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 1); /* Both KRST required. */
        qtest_writel(s, b + 8, 1);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 1);
        g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x200);
        g_assert_cmphex(qtest_readl(s, b + 0x300), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x308), ==, 7);
        g_assert_cmphex(qtest_readl(s, b + 0x18c), ==, 0x5c000001);
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 2);
        qtest_writel(s, b + 0x300, 4);
        qtest_set_irq_in(s, path, "reset-group", 0, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 1); /* Unselected group. */
        qtest_set_irq_in(s, path, "reset-group", 1, 1);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0x201);
        g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0);
        qtest_writeb(s, b + 8 + 3, 0x80);
        g_assert_cmphex(qtest_readl(s, b + 0xc), ==, 0);
        qtest_set_irq_in(s, path, "pin", 0, 1);
        qtest_set_irq_in(s, path, "application-reset", 0, 1);
    }
    qtest_system_reset(s);
    for (unsigned n = 0; n < ARRAY_SIZE(port_test_banks); n++) {
        uint64_t b = PORT_BASE(port_test_banks[n].n);

        g_assert_cmphex(qtest_readl(s, b + 0x300), ==, 0x100);
        g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 2);
        g_assert_cmphex(qtest_readl(s, b + 0x34), ==, 2);
        g_assert_cmphex(qtest_readl(s, b + 0x308), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x18c), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x170), ==, 0x10000003);
    }
    qtest_system_reset(s);
    for (unsigned n = 0; n < ARRAY_SIZE(port_test_banks); n++) {
        g_assert_cmphex(qtest_readl(s, PORT_BASE(port_test_banks[n].n) + 0x2c), ==, 0);
    }
    qtest_quit(s);
}

static void port_migration(bool legacy)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-port-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    const char *args = "-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off";
    QTestState *from, *to;

    if (legacy && !g_getenv("QTEST_QEMU_BINARY_PORT_OLD")) {
        g_test_skip("Set QTEST_QEMU_BINARY_PORT_OLD for pre-PORT migration");
        return;
    }
    from = legacy ? tc4z_migration_source_init("QTEST_QEMU_BINARY_PORT_OLD", args, NULL, true) :
                    qtest_init(args);
    to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");
    qtest_writel(from, 0x90000100, 0xabcde123);
    if (!legacy) {
        for (unsigned n = 0; n < ARRAY_SIZE(port_test_banks); n++) {
            uint64_t b = PORT_BASE(port_test_banks[n].n);
            g_autofree char *p = g_strdup_printf("/machine/soc/port%02u", port_test_banks[n].n);

            qtest_set_irq_in(from, p, "pin", 0, 1);
            qtest_set_irq_in(from, p, "alt", 15, 1);
            qtest_writel(from, b + 0x314, 0x11);
            qtest_writel(from, b + 0x20, 1);
            qtest_writel(from, b + 0x308, 7);
            qtest_writel(from, b + 0x18c, 0xdc00000c);
            qtest_writel(from, b + 0x30, 0xdc00000c);
        }
    }
    qtest_clock_set(to, qtest_clock_step(from, 137));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, 0x90000100), ==, 0xabcde123);
    for (unsigned n = 0; n < ARRAY_SIZE(port_test_banks); n++) {
        uint64_t b = PORT_BASE(port_test_banks[n].n);

        g_assert_cmphex(qtest_readl(to, b), ==, 0x00c8c000);
        g_assert_cmphex(qtest_readl(to, b + 0x20), ==, legacy ? 0 : 1);
        g_assert_cmphex(qtest_readl(to, b + 0x24), ==, legacy ? 0 : 3);
        g_assert_cmphex(qtest_readl(to, b + 0x308), ==, legacy ? 0 : 7);
        g_assert_cmphex(qtest_readl(to, b + 0x18c), ==, legacy ? 0 : 0x5c000004);
        qtest_writel(to, b + 0x314, 0);
        g_assert_cmphex(qtest_readl(to, b + 0x24), ==, legacy ? 0 : 1);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_port_migration(void)
{
    port_migration(false);
}

static void test_port_legacy_migration(void)
{
    port_migration(true);
}

static void dma_lcl_prepare(QTestState *s, bool run)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        qtest_writel(s, 0xf4410000 + unit * 0x4000, 0);
        smu_config(s, unit, 13, 11, 2);
        smu_config(s, unit, 13, 15, 2);
        qtest_writel(s, SMU_SAFE(unit) + 0x1c, 0xbc);
        qtest_writel(s, SMU_SAFE(unit) + 0x14, 1); /* IRQ0 for reaction 2. */
        qtest_writel(s, SMU_SAFE(unit) + 0x1c, 0);
        if (run) {
            qtest_writel(s, SMU_SAFE(unit), 0);
        }
    }
}

static void dma_lcl_check(QTestState *s, uint32_t status, unsigned count)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(unit, 13) + 0x18), ==, status);
        g_assert_cmphex(qtest_readl(s, SMU_SAFE(unit) + 0x28), ==, count << 4);
        g_assert_cmphex(qtest_readl(s, SMU_SAFE(unit) + 0x50), ==, status ? 1 : 0);
        g_assert_cmphex(qtest_readl(s, 0xf4410090 + unit * 0x4000), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0xf4410084 + unit * 0x4000), ==, 0);
    }
}

static void dma_lcl_clear(QTestState *s)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        qtest_writel(s, SMU_SAFE(unit), 5);
        qtest_writel(s, SMU_GROUP(unit, 13) + 0x18, 0x8800);
        qtest_writel(s, SMU_SAFE(unit) + 0x54, UINT32_MAX);
        qtest_writel(s, SMU_SRC(unit * 3), 1u << 25);
    }
    qtest_clock_step(s, 100); /* A pulse must not remain an active source. */
}

static void test_dma_lcltest(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    unsigned count = 0;

    dma_lcl_prepare(s, false);
    for (unsigned unit = 0; unit < 2; unit++) {
        qtest_writel(s, 0xf4410090 + unit * 0x4000, 1);
    }
    for (unsigned unit = 0; unit < 2; unit++) {
        qtest_writel(s, SMU_SAFE(unit), 0);
    }
    /* These alarms are ignored in START and not retained by the DMA. */
    dma_lcl_clear(s);
    dma_lcl_check(s, 0, 0);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t address = 0xf4410090 + unit * 0x4000;
        uint32_t mask = 1u << (11 + unit * 4);

        qtest_writel(s, address, 0);
        qtest_writel(s, address, 0xfffffffe);
        for (unsigned byte = 1; byte < 4; byte++) {
            qtest_writeb(s, address + byte, 0xff);
        }
        qtest_writew(s, address + 2, 0xffff);
        dma_lcl_check(s, 0, count);
        for (unsigned width = 1; width <= 4; width *= 2) {
            g_assert_cmphex(qtest_write_attrs(s, address, width,
                MEMTXATTRS_UNSPECIFIED, 1), ==, MEMTX_OK);
            dma_lcl_check(s, mask, ++count);
            for (unsigned safe = 0; safe < 2; safe++) {
                g_assert_true(qtest_readl(s, SMU_SRC(safe * 3)) & (1u << 24));
                qtest_writel(s, SMU_SRC(safe * 3), 1u << 25);
            }
            qtest_writel(s, address, 1); /* Status still latched: no repeat reaction. */
            qtest_clock_step(s, 100);
            dma_lcl_check(s, mask, count);
            for (unsigned safe = 0; safe < 2; safe++) {
                g_assert_false(qtest_readl(s, SMU_SRC(safe * 3)) & (1u << 24));
            }
            dma_lcl_clear(s);
            dma_lcl_check(s, 0, count);
        }
    }
    qtest_system_reset(s);
    dma_lcl_prepare(s, true);
    dma_lcl_check(s, 0, 0);
    qtest_writel(s, 0xf4414090, 1);
    dma_lcl_check(s, 0x8000, 1);
    qtest_quit(s);
}

static void test_dma_lcltest_access(void)
{
    QTestState *s = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs cpu = { .requester_id = 2, .pid = 0xb9 };
    MemTxAttrs user = { .requester_id = 2, .pid = 0xb9, .user = true };
    unsigned count = 0;
    uint64_t value;

    dma_lcl_prepare(s, true);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        uint32_t mask = 1u << (11 + unit * 4);

        for (unsigned width = 1; width <= 4; width *= 2) {
            g_assert_cmphex(qtest_read_attrs(s, b + 0x90, width, user, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0);
            g_assert_cmphex(qtest_write_attrs(s, b + 0x90, width, user, 1), ==, MEMTX_ERROR);
        }
        qtest_writel(s, b + 0x24, 12); /* PROTSE Run. */
        g_assert_cmphex(qtest_write_attrs(s, b + 0x90, 4, cpu, 1), ==, MEMTX_ERROR);
        qtest_writel(s, b + 0x24, 9); /* Config. */
        qtest_writel(s, b + 0x24, 0xc2b90000); /* TAG2, PRS3, VM1 required. */
        for (unsigned attr = 0; attr < 5; attr++) {
            MemTxAttrs wrong = cpu;
            if (attr == 0) {
                wrong.requester_id = 3;
            } else {
                wrong.pid = (uint8_t[]){ 0, 0xba, 0xc9, 0x39, 0xb1 }[attr];
            }
            g_assert_cmphex(qtest_write_attrs(s, b + 0x90, 4, wrong, 1), ==, MEMTX_ERROR);
            g_assert_cmphex(qtest_read_attrs(s, b + 0x90, 4, wrong, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0);
        }
        dma_lcl_check(s, 0, count);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x90, 4, cpu, 1), ==, MEMTX_OK);
        dma_lcl_check(s, mask, ++count);
        dma_lcl_clear(s);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x24, 4, cpu, 0x80000000), ==, MEMTX_OK);
        qtest_writel(s, b, 1);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x90, 4, cpu, 1), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x90, 4, cpu, &value), ==, MEMTX_ERROR);
        qtest_writel(s, b, 0);
        dma_lcl_check(s, 0, count);
    }
    qtest_quit(s);
}

static void test_dma_lcltest_migration(void)
{
    g_autofree char *directory = g_dir_make_tmp("tc4z-dma-lcl-migrate-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off");
    QTestState *to = qtest_init("-machine tc4z -global tc4z-soc.watchdog-boot-firmware=off -incoming defer");

    dma_lcl_prepare(from, true);
    qtest_writel(from, 0xf4410090, 1);
    for (unsigned safe = 0; safe < 2; safe++) {
        qtest_writel(from, SMU_SAFE(safe) + 0x54, UINT32_MAX);
    }
    qtest_writel(from, 0xf4414090, 1);
    dma_lcl_check(from, 0x8800, 2);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    dma_lcl_check(to, 0x8800, 2);
    dma_lcl_clear(to);
    dma_lcl_check(to, 0, 2);
    qtest_writel(to, 0xf4414090, 1);
    dma_lcl_check(to, 0x8000, 3);
    qtest_quit(from);
    qtest_quit(to);
    g_unlink(path);
    g_rmdir(directory);
}

static QTestState *dma_time_ocds_init(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                              "-global tc4z-soc.watchdog-boot-firmware=off");
    qtest_writel(s, 0xf0064410,
        (qtest_readl(s, 0xf0064410) & ~0x1f000000u) | (2u << 24));
    for (unsigned p = 0; p < 2; p++) {
        qtest_writel(s, 0xf4410000 + p * 0x4000, 0);
    }
    return s;
}

static void test_dma_time_ocds_retention(void)
{
    QTestState *s = dma_time_ocds_init();

    qtest_set_irq_in(s, "/machine/soc/smm", "ocds-enable", 0, 1);

    for (unsigned p = 0; p < 2; p++) {
        uint64_t b = 0xf4410000 + p * 0x4000;
        qtest_writel(s, b + 0x80, 1000 + p * 1000);
        qtest_writel(s, b + 0x8c, 0x12000000);
    }
    qtest_clock_step(s, 17);
    qtest_writel(s, 0xf0060114, 2u << 24);
    qtest_writel(s, 0xf00600c0, 2);
    qtest_qmp_eventwait(s, "RESET");
    for (unsigned p = 0; p < 2; p++) {
        uint64_t b = 0xf4410000 + p * 0x4000;
        /* Debug-domain TIMEOCS and System-domain TIME both survive. */
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0x02000000);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        qtest_writel(s, b, 0);
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==, 1000 + p * 1000);
    }
    qtest_clock_step(s, 3);
    for (unsigned p = 0; p < 2; p++) {
        g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", p);
        g_assert_cmpuint(qtest_readl(s, 0xf4410080 + p * 0x4000), ==, 1001 + p * 1000);
        qtest_set_irq_in(s, path, "time-ocds-enable", 0, 1);
        qtest_set_irq_in(s, path, "time-suspend", 0, 1);
    }
    qtest_clock_step(s, 1000);
    qtest_writel(s, 0xf00600c0, 2);
    qtest_qmp_eventwait(s, "RESET");
    for (unsigned p = 0; p < 2; p++) {
        uint64_t b = 0xf4410000 + p * 0x4000;
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0x22000000);
        qtest_writel(s, b, 0);
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==, 1001 + p * 1000);
    }
    qtest_clock_step(s, 17);
    for (unsigned p = 0; p < 2; p++) {
        g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", p);
        qtest_set_irq_in(s, path, "time-suspend", 0, 0);
    }
    qtest_clock_step(s, 19);
    for (unsigned p = 0; p < 2; p++) {
        g_assert_cmpuint(qtest_readl(s, 0xf4410080 + p * 0x4000), ==, 1001 + p * 1000);
    }
    qtest_clock_step(s, 1);
    for (unsigned p = 0; p < 2; p++) {
        g_assert_cmpuint(qtest_readl(s, 0xf4410080 + p * 0x4000), ==, 1002 + p * 1000);
    }
    qtest_system_reset(s);
    for (unsigned p = 0; p < 2; p++) {
        g_assert_cmphex(qtest_readl(s, 0xf441008c + p * 0x4000), ==, 0);
    }
    qtest_quit(s);
}

static void test_dma_time_ocds_suspend(void)
{
    QTestState *s = dma_time_ocds_init();
    MemTxAttrs user = { .user = true };

    for (unsigned p = 0; p < 2; p++) {
        g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", p);
        uint64_t b = 0xf4410000 + p * 0x4000;

        qtest_writel(s, b + 0x80, 0);
        qtest_writeb(s, b + 0x8f, 0x12);
        qtest_set_irq_in(s, path, "time-suspend", 0, 1);
        qtest_clock_step(s, 47); /* Request alone, OEN=0: still counting. */
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==, 2);
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0x02000000);
        qtest_set_irq_in(s, path, "time-ocds-enable", 0, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0x22000000);
        qtest_writeb(s, b + 0x8f, 0); /* No SUS_P, no change to SUS or SUSSTA. */
        qtest_clock_step(s, 1000);
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==, 2);
        qtest_set_irq_in(s, path, "time-ocds-enable", 0, 0);
        qtest_clock_step(s, 12);
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==, 2);
        qtest_clock_step(s, 1);
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==, 3);
        qtest_set_irq_in(s, path, "time-ocds-enable", 0, 1);
        qtest_writel(s, b + 0x8c, 0x30000000); /* SUS=0, RO SUSSTA cannot force freeze. */
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0);
        qtest_clock_step(s, 20);
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==, 4);
        qtest_writel(s, b + 0x8c, 0x12000000);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x8c, 4, user, 0x10000000), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0x22000000);

        /* Counter suspension does not suspend DMA moves or timestamp append. */
        qtest_writel(s, b + 0x80, 0x76543210);
        qtest_writel(s, 0xb0400100, 0xdeadbeef);
        qtest_writel(s, 0xb0400104, 0xc0cac01a);
        qtest_memset(s, 0xb0480100, 0, 12);
        dma_test_config(s, b, 0, 2 | (2u << 21) | (1u << 19), 0x08400088);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0xdeadbeef);
        g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0xc0cac01a);
        g_assert_cmphex(qtest_readl(s, 0xb0480108), ==, 0x76543210);
        g_assert_cmphex(qtest_readl(s, b + 0x80), ==, 0x76543210);
        qtest_writel(s, b, 1);
        qtest_clock_step(s, 2000);
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0x22000000);
        qtest_writel(s, b, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x80), ==, 0x76543210);
        qtest_writel(s, b + 0x80, UINT32_MAX);
        qtest_set_irq_in(s, path, "time-suspend", 0, 0);
        qtest_clock_step(s, 20);
        g_assert_cmphex(qtest_readl(s, b + 0x80), ==, 0);
        qtest_set_irq_in(s, path, "time-ocds-enable", 0, 0);
    }
    qtest_quit(s);
}

static void dma_time_ocds_migration(bool legacy)
{
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_DMA_TIME_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_DMA_TIME_OLD is not set");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-dma-time-ocds-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_DMA_TIME_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    uint32_t ccu = (qtest_readl(from, 0xf0064410) & ~0x1f000000u) | (2u << 24);
    qtest_writel(from, 0xf0064410, ccu);
    for (unsigned p = 0; p < 2; p++) {
        uint64_t b = 0xf4410000 + p * 0x4000;
        qtest_writel(from, b, 0);
        qtest_writel(from, b + 0x80, 1000 + p * 1000);
        qtest_writel(from, b + 0x8c, 0x12000000);
    }
    qtest_clock_step(from, 7);
    for (unsigned p = 0; !legacy && p < 2; p++) {
        g_autofree char *device = g_strdup_printf("/machine/soc/dma%u", p);
        qtest_set_irq_in(from, device, "time-ocds-enable", 0, 1);
        qtest_set_irq_in(from, device, "time-suspend", 0, 1);
    }
    if (legacy) {
        qtest_writel(from, 0xf0064410, ccu & ~0x1f000000u);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_clock_step(to, 1000);
    for (unsigned p = 0; p < 2; p++) {
        uint64_t b = 0xf4410000 + p * 0x4000;
        g_assert_cmpuint(qtest_readl(to, b + 0x80), ==, 1000 + p * 1000);
        g_assert_cmphex(qtest_readl(to, b + 0x8c), ==, legacy ? 0x02000000 : 0x22000000);
    }
    if (legacy) {
        qtest_writel(to, 0xf0064410, ccu);
    } else {
        qtest_set_irq_in(to, "/machine/soc/dma0", "time-suspend", 0, 0);
    }
    qtest_clock_step(to, 12);
    g_assert_cmpuint(qtest_readl(to, 0xf4410080), ==, 1000);
    qtest_clock_step(to, 1);
    g_assert_cmpuint(qtest_readl(to, 0xf4410080), ==, 1001);
    g_assert_cmpuint(qtest_readl(to, 0xf4414080), ==, legacy ? 2001 : 2000);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_dma_time_ocds_migration(void)
{
    dma_time_ocds_migration(false);
}

static void test_dma_time_ocds_legacy_migration(void)
{
    dma_time_ocds_migration(true);
}

#define MDIO_MAC(p) (0xf9010000u + (p) * 0x2000)
#define MDIO_BUSY_TEST (1u << 22)
#define MDIO_FAST (1u << 31)
#define MDIO_PSE (1u << 30)

static void mdio_test_config(QTestState *s)
{
    uint32_t ccu = qtest_readl(s, 0xf0064414);
    qtest_writel(s, 0xf0064414, (ccu & ~15u) | 1); /* 100 MHz */
    qtest_writel(s, 0xf9000000, 0);
    qtest_writel(s, 0xf9000018, 3);
}

static QTestState *mdio_test_init(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                              "-global tc4z-soc.watchdog-boot-firmware=off");
    mdio_test_config(s);
    return s;
}

static void test_geth_mdio_registers(void)
{
    QTestState *s = mdio_test_init();

    for (unsigned p = 0; p < 2; p++) {
        uint32_t b = MDIO_MAC(p);

        qtest_writel(s, b + 0x200, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, b + 0x200), ==, 0x03ffffff);
        qtest_writew(s, b + 0x200, 0xa55a);
        qtest_writeb(s, b + 0x203, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x200), ==, 0x01ffa55a);
        qtest_writel(s, b + 0x220, 1u << 31);
        qtest_writew(s, b + 0x204, 0x1234);
        qtest_writeb(s, b + 0x207, 0xff);
        qtest_writeb(s, b + 0x206, 3);
        g_assert_cmphex(qtest_readl(s, b + 0x204), ==, 0xc0031234);
        /* Setting BUSY last starts one 33-bit Clause 22 frame. */
        qtest_writeb(s, b + 0x206, 0x43);
        qtest_writel(s, b + 0x200, 0);
        qtest_writel(s, b + 0x204, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x200), ==, 0x01ffa55a);
        g_assert_true(qtest_readl(s, b + 0x204) & MDIO_BUSY_TEST);
        qtest_clock_step(s, 1319);
        g_assert_true(qtest_readl(s, b + 0x204) & MDIO_BUSY_TEST);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, b + 0x204), ==, 0xc003ffff);
        /* No PHY drives TA or data: no connection, and reads return ones. */
        g_assert_cmphex(qtest_readl(s, b + 0x21c), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0xb0), ==, 2);
        g_assert_cmphex(qtest_readb(s, b + 0x214), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0xb0), ==, 2);
        g_assert_cmphex(qtest_readb(s, b + 0x215), ==, 0x10);
        g_assert_cmphex(qtest_readl(s, b + 0xb0), ==, 0);
        qtest_writel(s, b + 0x290, 1);
        qtest_writel(s, b + 0x204, 0xc041a55a); /* Write retains SDATA. */
        qtest_clock_step(s, 1320);
        g_assert_cmphex(qtest_readl(s, b + 0x204), ==, 0xc001a55a);
        g_assert_cmphex(qtest_readl(s, b + 0x214), ==, 0x1000);
        qtest_writeb(s, b + 0x214, 0xff);
        g_assert_cmphex(qtest_readl(s, b + 0x214), ==, 0x1000);
        qtest_writeb(s, b + 0x215, 0x10);
        g_assert_cmphex(qtest_readl(s, b + 0x214), ==, 0);
    }
    qtest_quit(s);
}

/* Check the complete wire frame, including each TA direction and data bit. */
static void mdio_test_frame(QTestState *s, unsigned port, uint32_t frame,
                            bool read, bool ack, uint16_t response,
                            unsigned preamble, unsigned half_ns)
{
    for (unsigned bit = 0; bit < preamble + 32; bit++) {
        int body = (int)bit - preamble;
        bool oe = !read || body < 14;
        bool data = body < 0 || !oe || ((frame >> (31 - body)) & 1);
        bool input = body == 15 ? !ack :
                     body >= 16 ? (response >> (31 - body)) & 1 : true;

        qtest_set_irq_in(s, "/machine/soc/geth", "mdio-in", port, input);
        g_assert_false(qtest_get_irq(s, port * 3));
        g_assert_cmpint(qtest_get_irq(s, port * 3 + 1), ==, data);
        g_assert_cmpint(qtest_get_irq(s, port * 3 + 2), ==, oe);
        qtest_clock_step(s, half_ns - 1);
        g_assert_false(qtest_get_irq(s, port * 3));
        g_assert_true(qtest_readl(s, MDIO_MAC(port) + 0x204) & MDIO_BUSY_TEST);
        qtest_clock_step(s, 1);
        g_assert_true(qtest_get_irq(s, port * 3));
        qtest_clock_step(s, half_ns);
        g_assert_false(qtest_get_irq(s, port * 3));
    }
}

static void test_geth_mdio_wire(void)
{
    QTestState *s = mdio_test_init();
    qtest_irq_intercept_out_named(s, "/machine/soc/geth", "mdio");

    for (unsigned p = 0; p < 2; p++) {
        uint32_t b = MDIO_MAC(p);
        for (unsigned c22 = 0; c22 < 2; c22++) {
            for (unsigned pse = 0; pse < 2; pse++) {
                for (unsigned skip = 0; skip < 2; skip++) {
                    for (unsigned cmd = 1; cmd <= 3; cmd++) {
                        unsigned phy = (p * 13 + cmd * 7 + pse) & 31;
                        unsigned dev = (cmd * 11 + p) & 31;
                        unsigned reg = 0x9a5c, value = 0xc35a;
                        unsigned op = c22 && cmd != 1 ? 2 : cmd;
                        uint32_t header = (c22 ? 1u << 30 : 0) |
                            (op << 28) | (phy << 23) |
                            ((c22 ? reg & 31 : dev) << 18);
                        bool addr_frame = !c22 && !skip;

                        qtest_writel(s, b + 0x220, c22 ? 1u << phy : 0);
                        qtest_writel(s, b + 0x200, (dev << 21) | (phy << 16) | reg);
                        qtest_writel(s, b + 0x204, MDIO_FAST | MDIO_BUSY_TEST |
                            (pse ? MDIO_PSE : 0) | (skip << 18) | (cmd << 16) | value);
                        if (addr_frame) {
                            mdio_test_frame(s, p, (phy << 23) | (dev << 18) |
                                            (2 << 16) | reg,
                                            false, false, 0, pse ? 1 : 32, 20);
                            g_assert_true(qtest_readl(s, b + 0x204) & MDIO_BUSY_TEST);
                        }
                        mdio_test_frame(s, p, header | (2 << 16) | value,
                                        cmd != 1, true, 0x69a5, pse ? 1 : 32, 20);
                        g_assert_cmphex(qtest_readl(s, b + 0x204) & 0x40ffff, ==,
                                        cmd == 1 ? value : 0x69a5);
                        g_assert_false(qtest_get_irq(s, p * 3 + 2));
                        g_assert_true(qtest_get_irq(s, p * 3 + 1));
                        /* POST_READ uses wire opcode 10; the PHY owns its pointer. */
                        g_assert_cmphex(qtest_readl(s, b + 0x200) & 0xffff, ==, reg);
                    }
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_geth_mdio_clock_reset(void)
{
    static const unsigned dividers[] = {62, 102, 122, 142, 162, 202,
                                        4, 6, 8, 10, 12, 14, 16, 18};
    QTestState *s = mdio_test_init();
    for (unsigned p = 0; p < 2; p++) {
        uint32_t b = MDIO_MAC(p);
        qtest_writel(s, b + 0x220, 1);
        for (unsigned n = 0; n < ARRAY_SIZE(dividers); n++) {
            uint32_t control = n < 6 ? n << 19 : MDIO_FAST | ((n - 6) << 19);
            qtest_writel(s, b + 0x204, control | MDIO_PSE | 0x430000);
            qtest_clock_step(s, 33 * dividers[n] * 10 - 1);
            g_assert_true(qtest_readl(s, b + 0x204) & MDIO_BUSY_TEST);
            qtest_clock_step(s, 1);
            g_assert_false(qtest_readl(s, b + 0x204) & MDIO_BUSY_TEST);
        }
        for (unsigned gate = 0; gate < 4; gate++) {
            uint32_t ccu = qtest_readl(s, 0xf0064414);
            uint32_t address = gate == 0 ? 0xf9000000 :
                               gate == 1 ? 0xf9000018 : 0xf0064414;
            uint32_t paused = gate == 0 ? 1 : gate == 1 ? 3 & ~(1u << p) :
                              (ccu & ~15u) | (gate == 3 ? 2 : 0);
            uint32_t resumed = gate == 0 ? 0 : gate == 1 ? 3 : ccu;
            qtest_writel(s, b + 0x204, 0xc0430000);
            qtest_clock_step(s, 657); /* Halt inside a CSR cycle. */
            qtest_writel(s, address, paused);
            if (gate != 3) {
                qtest_clock_step(s, 10000);
                g_assert_true(qtest_readl(s, b + 0x204) & MDIO_BUSY_TEST);
                qtest_writel(s, address, resumed);
            }
            qtest_clock_step(s, (gate == 3 ? 1326 : 663) - 1);
            g_assert_true(qtest_readl(s, b + 0x204) & MDIO_BUSY_TEST);
            qtest_clock_step(s, 1);
            g_assert_false(qtest_readl(s, b + 0x204) & MDIO_BUSY_TEST);
            qtest_writel(s, address, resumed);
        }
    }
    /* Both active ports are cancelled by SWR and by the paired kernel reset. */
    for (unsigned kernel = 0; kernel < 2; kernel++) {
        for (unsigned p = 0; p < 2; p++) {
            qtest_writel(s, MDIO_MAC(p) + 0x204, 0x80430000);
        }
        qtest_clock_step(s, 100);
        if (kernel) {
            qtest_writel(s, 0xf900000c, 1);
            qtest_writel(s, 0xf9000010, 1);
        } else {
            qtest_writel(s, 0xf901f000, 1);
        }
        qtest_clock_step(s, 40);
        for (unsigned p = 0; p < 2; p++) {
            g_assert_cmphex(qtest_readl(s, MDIO_MAC(p) + 0x204), ==, 0);
            g_assert_cmphex(qtest_readl(s, MDIO_MAC(p) + 0x214), ==, 0);
        }
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, 0xf901f008), ==, 0);
    }
    qtest_quit(s);
}

static void test_geth_mdio_irq(void)
{
    QTestState *s = mdio_test_init();
    qtest_irq_intercept_out_named(s, "/machine/soc/geth", "sysbus-irq");
    for (unsigned p = 0; p < 2; p++) {
        uint32_t b = MDIO_MAC(p);
        qtest_writel(s, b + 0x290, 1);
        qtest_writel(s, b + 0x218, 0x1000);
        qtest_writel(s, b + 0x224, 7);
        qtest_writel(s, b + 0x218, 0x3008); /* Completion is only in view 0. */
        g_assert_cmphex(qtest_readl(s, b + 0x218), ==, 8);
        qtest_writel(s, b + 0x200, 31u << 16);
        qtest_writel(s, b + 0x220, 1u << 31);
        qtest_set_irq_in(s, "/machine/soc/geth", "mdio-in", p, 0);
        qtest_writel(s, b + 0x204, 0xc0430000);
        qtest_clock_step(s, 1320);
        g_assert_true(qtest_get_irq(s, 20));
        g_assert_cmphex(qtest_readl(s, b + 0x21c), ==, 1u << 31);
        g_assert_cmphex(qtest_readl(s, b + 0x214), ==, 8);
        g_assert_cmphex(qtest_readl(s, b + 0xb0), ==, 2);
        g_assert_cmphex(qtest_readl(s, b + 0x1020), ==, 1u << 16);
        g_assert_cmphex(qtest_readl(s, 0xf901f008), ==, 1u << 17);
        qtest_writel(s, b + 0x214, 8);
        g_assert_true(qtest_get_irq(s, 20)); /* Completion remains in view 0. */
        qtest_writel(s, b + 0x224, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x214), ==, 0x1000);
        qtest_writel(s, b + 0x214, 0x1000);
        g_assert_false(qtest_get_irq(s, 20));
        qtest_writel(s, b + 0x218, 0);
        qtest_set_irq_in(s, "/machine/soc/geth", "mdio-in", p, -1);
        qtest_writel(s, b + 0x204, 0xc0430000);
        qtest_clock_step(s, 1320);
        g_assert_cmphex(qtest_readl(s, b + 0x21c), ==, 0);
        g_assert_true(qtest_get_irq(s, 20)); /* Disconnect view 7 still enabled. */
        qtest_writel(s, b + 0x224, 7);
        qtest_writel(s, b + 0x214, 8);
        g_assert_false(qtest_get_irq(s, 20));
        g_assert_cmphex(qtest_readl(s, b + 0xb0), ==, 2); /* Masked completion. */
        qtest_writel(s, b + 0x224, 0);
        qtest_writel(s, b + 0x214, 0x1000);
    }
    qtest_quit(s);
}

static void geth_mdio_migration(bool legacy)
{
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_MDIO_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_MDIO_OLD is not set");
        return;
    }
    for (unsigned gated = 0; gated < (legacy ? 1 : 2); gated++) {
        g_autofree char *directory = g_dir_make_tmp("tc4z-mdio-XXXXXX", NULL);
        g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
        g_autofree char *uri = g_strdup_printf("unix:%s", path);
        QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_MDIO_OLD" : NULL,
            "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
        QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                                   "-global tc4z-soc.watchdog-boot-firmware=off");
        mdio_test_config(from);
        qtest_writel(from, 0xb0400100, 0x69a55a96);
        if (!legacy) {
            for (unsigned p = 0; p < 2; p++) {
                qtest_writel(from, MDIO_MAC(p) + 0x220, 1);
                qtest_writel(from, MDIO_MAC(p) + 0x204, 0xc0430000);
            }
            qtest_clock_step(from, 657);
            if (gated) {
                qtest_writel(from, 0xf9000000, 1);
            }
        }
        qtest_clock_set(to, qtest_clock_step(from, 1));
        qtest_qmp_assert_success(to,
            "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
        qtest_qmp_assert_success(from,
            "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
        tc4z_wait_migration(from);
        tc4z_wait_migration(to);
        g_assert_cmphex(qtest_readl(to, 0xb0400100), ==, 0x69a55a96);
        if (gated) {
            qtest_clock_step(to, 10000);
            g_assert_true(qtest_readl(to, MDIO_MAC(0) + 0x204) & MDIO_BUSY_TEST);
            qtest_writel(to, 0xf9000000, 0);
        }
        qtest_clock_step(to, legacy ? 10000 : gated ? 662 : 661);
        for (unsigned p = 0; p < 2; p++) {
            g_assert_cmphex(qtest_readl(to, MDIO_MAC(p) + 0x204), ==,
                            legacy ? 0 : 0xc0430000);
        }
        qtest_clock_step(to, 1);
        for (unsigned p = 0; p < 2; p++) {
            g_assert_cmphex(qtest_readl(to, MDIO_MAC(p) + 0x204), ==,
                            legacy ? 0 : 0xc003ffff);
        }
        qtest_quit(from);
        qtest_quit(to);
        g_rmdir(directory);
    }
}

static void test_geth_mdio_migration(void)
{
    geth_mdio_migration(false);
}

static void test_geth_mdio_legacy_migration(void)
{
    geth_mdio_migration(true);
}

/* Staged tests, to be inserted before main() after the DMA build is archived. */
static uint32_t smm_test_read(QTestState *s, unsigned off, unsigned size,
                               MemTxAttrs attrs)
{
    uint64_t value;

    g_assert_cmphex(qtest_read_attrs(s, 0xf0060000 + off, size, attrs, &value),
                    ==, MEMTX_OK);
    return value;
}

static void test_smm_access_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = 0xf0060000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs user = { .requester_id = 0, .pid = 0x81, .user = true };
    MemTxAttrs wrong = { .requester_id = 6, .pid = 0x81 };
    uint64_t value;
    const unsigned readonly[] = { 8, 0xfc, 0x100, 0x104, 0x108, 0x120, 0x124 };
    const unsigned ep[] = { 0xc0, 0x110, 0x114, 0x118, 0x128, 0x154 };

    g_assert_cmphex(smm_test_read(s, 8, 4, cpu), ==, 0x00c5c013);
    g_assert_cmphex(smm_test_read(s, 0x14, 4, cpu), ==, 0x4c000000);
    g_assert_cmphex(smm_test_read(s, 0x58, 4, cpu), ==, 0x4c000000);
    for (unsigned i = 0; i < ARRAY_SIZE(readonly); i++) {
        g_assert_cmphex(qtest_write_attrs(s, b + readonly[i], 4, cpu, UINT32_MAX),
                        ==, MEMTX_ERROR);
    }
    qtest_writel(s, b + 0x128, 0x12345678);
    /* An unauthorized software reset must fail before any reset side effect. */
    qtest_writel(s, b + 0x114, 1u << 24);
    for (unsigned i = 0; i < ARRAY_SIZE(ep); i++) {
        g_assert_cmphex(qtest_write_attrs(s, b + ep[i], 4, user, 2), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + ep[i], 4, wrong, 2), ==, MEMTX_ERROR);
    }
    qtest_clock_step(s, 1000);
    g_assert_cmphex(smm_test_read(s, 0x128, 4, cpu), ==, 0x12345678);
    g_assert_cmphex(smm_test_read(s, 0x104, 4, cpu), ==, 4);
    g_assert_cmphex(smm_test_read(s, 0x154, 4, cpu), ==, 0);

    /* Lock E: otherwise-authorized writes now fail; reads retain their APU. */
    g_assert_cmphex(qtest_write_attrs(s, b + 0xc, 4, cpu, 12), ==, MEMTX_OK);
    for (unsigned i = 0; i < ARRAY_SIZE(ep); i++) {
        g_assert_cmphex(qtest_write_attrs(s, b + ep[i], 4, cpu, 2), ==, MEMTX_ERROR);
    }
    g_assert_cmphex(smm_test_read(s, 0x128, 4, cpu), ==, 0x12345678);
    /* RDA blocks protected reads, but U status/configuration reads remain. */
    qtest_writel(s, b + 0x20, 0);
    const unsigned apu_reads[] = { 8, 0xc0, 0x110, 0x114, 0x118, 0x120, 0x124, 0x128 };
    for (unsigned i = 0; i < ARRAY_SIZE(apu_reads); i++) {
        g_assert_cmphex(qtest_read_attrs(s, b + apu_reads[i], 4, cpu, &value),
                        ==, MEMTX_ERROR);
    }
    g_assert_cmphex(smm_test_read(s, 0x104, 4, cpu), ==, 4);
    g_assert_cmphex(smm_test_read(s, 0x154, 4, cpu), ==, 0);
    g_assert_cmphex(smm_test_read(s, 0xc, 4, cpu), ==, 4);
    g_assert_cmphex(smm_test_read(s, 0x20, 4, cpu), ==, 0);
    qtest_writel(s, b + 0x10, 12); /* SE now blocks APU programming. */
    g_assert_cmphex(qtest_write_attrs(s, b + 0x20, 4, cpu, UINT32_MAX), ==, MEMTX_ERROR);
    g_assert_cmphex(smm_test_read(s, 0x20, 4, cpu), ==, 0);
    qtest_quit(s);
}

static void test_smm_prot_owner_widths(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = 0xf0060000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs cpu3 = { .requester_id = 6, .pid = 0x81 };
    MemTxAttrs user = { .requester_id = 0, .pid = 0x81, .user = true };

    /* APU config uses SE; an E owner mismatch cannot bypass this split. */
    g_assert_cmphex(qtest_write_attrs(s, b + 0xc, 4, cpu, 0xc6000000), ==, MEMTX_OK);
    g_assert_cmphex(smm_test_read(s, 0xc, 4, cpu), ==, 0x46000000);
    g_assert_cmphex(qtest_write_attrs(s, b + 0xc, 4, cpu, 12), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x128, 4, cpu, 1), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x18, 4, cpu, 1u << 6), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x128, 4, cpu3, 0xaabbccdd), ==, MEMTX_OK);
    for (unsigned lane = 0; lane < 4; lane++) {
        g_assert_cmphex(smm_test_read(s, 0x128 + lane, 1, cpu3), ==,
                        (0xaabbccddu >> (8 * lane)) & 0xff);
    }
    g_assert_cmphex(qtest_write_attrs(s, b + 0x128, 2, cpu3, 0x1122), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x12b, 1, cpu3, 0x33), ==, MEMTX_OK);
    g_assert_cmphex(smm_test_read(s, 0x128, 4, cpu3), ==, 0x33bb1122);
    /* Partial state writes preserve TAG/ODEF. Invalid transition is atomic. */
    g_assert_cmphex(qtest_write_attrs(s, b + 0xc, 1, cpu3, 9), ==, MEMTX_ERROR);
    g_assert_cmphex(smm_test_read(s, 0xc, 4, cpu3), ==, 0x46000000);
    g_assert_cmphex(qtest_write_attrs(s, b + 0xc, 1, cpu3, 12), ==, MEMTX_OK);
    g_assert_cmphex(smm_test_read(s, 0xc, 4, cpu3), ==, 0x46000004);
    g_assert_cmphex(qtest_write_attrs(s, b + 0xc, 4, cpu3, 0xc000000b), ==, MEMTX_ERROR);
    g_assert_cmphex(smm_test_read(s, 0xc, 4, cpu3), ==, 0x46000004);
    g_assert_cmphex(qtest_write_attrs(s, b + 0xc, 1, cpu3, 9), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x128, 4, cpu3, 0x55667788), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x10, 1, user, 12), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x1b, 1, user, 0xff), ==, MEMTX_ERROR);
    qtest_quit(s);
}

static void test_smm_cs_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = 0xf0060000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs cs = { .requester_id = 12, .pid = 0x81, .secure = true };
    uint64_t value;

    for (unsigned i = 0; i < 2; i++) {
        unsigned off = i ? 0x58 : 0x14;
        g_assert_cmphex(smm_test_read(s, off, 4, cpu), ==, 0x4c000000);
        g_assert_cmphex(qtest_write_attrs(s, b + off, 4, cpu, 0x80000000), ==, MEMTX_ERROR);
    }
    g_assert_cmphex(qtest_read_attrs(s, b + 0x11c, 4, cpu, &value), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x11c, 4, cpu, 5), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x38, 4, cpu, UINT32_MAX), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x11c, 4, cs, 5), ==, MEMTX_OK);
    g_assert_cmphex(smm_test_read(s, 0x11c, 4, cs), ==, 5);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x58, 1, cs, 12), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x11c, 4, cs, 0), ==, MEMTX_ERROR);
    /* CSE protects ACCENCS independently of CE. */
    g_assert_cmphex(qtest_write_attrs(s, b + 0x38, 4, cs, 0), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x58, 1, cs, 9), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x11c, 4, cs, 0), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x38, 4, cs, 1u << 12), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x11c, 4, cs, 3), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x14, 1, cs, 12), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x38, 4, cs, UINT32_MAX), ==, MEMTX_ERROR);
    g_assert_cmphex(smm_test_read(s, 0x38, 4, cpu), ==, 1u << 12);
    qtest_quit(s);
}

static void test_smm_dma_apu(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = 0xf0060000;
    const uint64_t dma = 0xf4410000;

    qtest_writel(s, dma, 0);
    for (unsigned mode = 0; mode < 3; mode++) {
        bool allow = mode == 2;

        qtest_writel(s, b + 0x128, 0x11223344);
        qtest_writel(s, b + 0x18, 0x10000003 | ((mode != 1) << 16));
        qtest_writel(s, 0xb0400100, 0xaabbccdd);
        dma_test_config(s, dma, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, dma + 0x1030, 0x80000000 | (mode != 0));
        qtest_writel(s, dma + 0x200c, b + 0x128);
        qtest_writel(s, dma + 0x104c, UINT32_MAX);
        qtest_writel(s, dma + 0x201c, 1u << 31);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, b + 0x128), ==, allow ? 0xaabbccdd : 0x11223344);
        g_assert_cmphex(qtest_readl(s, dma + 0x1048), ==, allow ? 0 : 1u << 17);
    }
    qtest_quit(s);
}

static void test_smm_vm_prs_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = 0xf0060000;
    uint64_t value;

    /* Select VM3 and PRS5 for writes, VM2 and PRS4 for reads. */
    qtest_writel(s, b + 0x28, (1u << 19) | (1u << 2));
    qtest_writel(s, b + 0x2c, (1u << 21) | (1u << 4));
    for (unsigned read = 0; read < 2; read++) {
        for (unsigned mismatch = 0; mismatch < 3; mismatch++) {
            unsigned vm = (read ? 2 : 3) ^ (mismatch == 1);
            unsigned prs = (read ? 4 : 5) ^ (mismatch == 2);
            MemTxAttrs attrs = { .requester_id = 0, .pid = 0x88 | vm | (prs << 4) };
            MemTxResult status = read ? qtest_read_attrs(s, b + 0x128, 4, attrs, &value) :
                qtest_write_attrs(s, b + 0x128, 4, attrs, 0x12345678);
            g_assert_cmphex(status, ==, mismatch ? MEMTX_ERROR : MEMTX_OK);
        }
    }
    /* An invalid VM/PRS attribute bypasses that dimension, not the TAG. */
    MemTxAttrs plain = { .requester_id = 0 };
    g_assert_cmphex(qtest_write_attrs(s, b + 0x128, 4, plain, 0xaabbccdd), ==, MEMTX_OK);
    g_assert_cmphex(smm_test_read(s, 0x128, 4, plain), ==, 0xaabbccdd);
    plain.requester_id = 6;
    g_assert_cmphex(qtest_write_attrs(s, b + 0x128, 4, plain, 0), ==, MEMTX_ERROR);
    /* Reserved mask bits cannot grant VM/PRS or out-of-range TAGs. */
    qtest_writel(s, b + 0x28, UINT32_MAX);
    qtest_writel(s, b + 0x2c, UINT32_MAX);
    qtest_writel(s, b + 0x1c, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x00ff00ff);
    g_assert_cmphex(qtest_readl(s, b + 0x2c), ==, 0x00ff00ff);
    g_assert_cmphex(qtest_readl(s, b + 0x1c), ==, 0xff);
    plain.requester_id = 39;
    g_assert_cmphex(qtest_write_attrs(s, b + 0x128, 4, plain, 1), ==, MEMTX_OK);
    plain.requester_id = 40;
    g_assert_cmphex(qtest_write_attrs(s, b + 0x128, 4, plain, 2), ==, MEMTX_ERROR);
    qtest_quit(s);
}

static void test_smm_protection_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_SMM_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_SMM_OLD is required for SMM migration");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-smm-prot-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_SMM_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = 0xf0060000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs cs = { .requester_id = 12, .pid = 0x81, .secure = true };

    qtest_writel(from, b + 0x128, 0x12345678);
    qtest_writel(from, b + 0xc, 12);
    if (!legacy) {
        g_assert_cmphex(qtest_write_attrs(from, b + 0x11c, 4, cs, 5), ==, MEMTX_OK);
        g_assert_cmphex(qtest_write_attrs(from, b + 0x58, 4, cs, 12), ==, MEMTX_OK);
        g_assert_cmphex(qtest_write_attrs(from, b + 0x14, 4, cs, 12), ==, MEMTX_OK);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(smm_test_read(to, 0x128, 4, cpu), ==, 0x12345678);
    g_assert_cmphex(smm_test_read(to, 0xc, 4, cpu), ==, 4);
    g_assert_cmphex(qtest_write_attrs(to, b + 0x128, 4, cpu, 0), ==, MEMTX_ERROR);
    g_assert_cmphex(smm_test_read(to, 0x58, 4, cpu), ==, legacy ? 0x4c000000 : 0x4c000004);
    g_assert_cmphex(smm_test_read(to, 0x14, 4, cpu), ==, legacy ? 0x4c000000 : 0x4c000004);
    if (!legacy) {
        g_assert_cmphex(smm_test_read(to, 0x11c, 4, cs), ==, 5);
        g_assert_cmphex(qtest_write_attrs(to, b + 0x11c, 4, cs, 0), ==, MEMTX_ERROR);
    }
    qtest_qmp_assert_success(to, "{ 'execute': 'system_reset' }");
    qtest_qmp_eventwait(to, "RESET");
    g_assert_cmphex(smm_test_read(to, 0xc, 4, cpu), ==, 0);
    g_assert_cmphex(smm_test_read(to, 0x14, 4, cpu), ==, 0x4c000000);
    g_assert_cmphex(smm_test_read(to, 0x58, 4, cpu), ==, 0x4c000000);
    g_assert_cmphex(smm_test_read(to, 0x128, 4, cpu), ==, 0);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

/* UM 9.3.8: REQSLP_SLEEP / SHSEQREQx are independent of software DISR. */
static void dma_test_power_input(QTestState *s, unsigned unit, unsigned kind,
                                 bool level)
{
    g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", unit);

    qtest_set_irq_in(s, path, kind ? "shutdown-request" : "sleep-request",
                     0, level);
}

static QTestState *dma_power_test_init(void)
{
    return qtest_init("-machine tc4z -nic none "
                      "-global tc4z-soc.watchdog-boot-firmware=off");
}

static void test_dma_power_access(void)
{
    const unsigned blocked[] = { 0x80, 0x84, 0x88, 0x90, 0x1030, 0x1038,
                                 0x1040, 0x1044, 0x1048, 0x104c,
                                 0x1800, 0x1a00, 0x1e00, 0x2008 };
    const unsigned allowed[] = { 0, 4, 8, 0x24, 0x28, 0x8c, 0x1000,
                                 0x1004, 0x1008, 0x100c, 0x1010, 0x1014,
                                 0x1020 };
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    uint64_t value;

    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned kind = 0; kind < 2; kind++) {
            QTestState *s = dma_power_test_init();
            uint64_t b = 0xf4410000 + unit * 0x4000;

            qtest_writel(s, b, 0);
            dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
            qtest_writel(s, b + 0x80, 123);
            dma_test_power_input(s, unit, kind, true);
            g_assert_cmphex(qtest_readl(s, b), ==, 2);
            for (unsigned i = 0; i < ARRAY_SIZE(blocked); i++) {
                g_assert_cmphex(qtest_read_attrs(s, b + blocked[i], 4, cpu,
                                                &value), ==, MEMTX_ERROR);
                g_assert_cmphex(qtest_write_attrs(s, b + blocked[i], 4, cpu, 0),
                                ==, MEMTX_ERROR);
            }
            for (unsigned i = 0; i < ARRAY_SIZE(allowed); i++) {
                g_assert_cmphex(qtest_read_attrs(s, b + allowed[i], 4, cpu,
                                                &value), ==, MEMTX_OK);
            }
            g_assert_cmphex(qtest_write_attrs(s, b + 0x1000, 4, cpu, 0x10000001),
                            ==, MEMTX_OK);
            qtest_writel(s, b, 0); /* Clearing DISR cannot override hardware. */
            g_assert_cmphex(qtest_readl(s, b), ==, 2);
            qtest_clock_step(s, 1600);
            dma_test_power_input(s, unit, kind, false);
            g_assert_cmphex(qtest_readl(s, b), ==, 0);
            g_assert_cmpuint(qtest_readl(s, b + 0x80), >, 123);
            g_assert_cmphex(qtest_readl(s, b + 0x1000), ==, 0x10000001);
            g_assert_cmphex(qtest_readl(s, b + 0x2008), ==, 0xb0400100);
            g_assert_cmphex(qtest_readl(s, b + 0x84), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x1048), ==, 0);
            qtest_quit(s);
        }
    }
}

static void test_dma_power_drain(void)
{
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    uint64_t value;

    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned kind = 0; kind < 2; kind++) {
            QTestState *s = dma_power_test_init();
            uint64_t b = 0xf4410000 + unit * 0x4000;
            uint64_t irq = 0xf4432000 + ((unit ? 608 : 460) + 1) * 4;

            qtest_writel(s, b, 0);
            qtest_writel(s, 0xb0400100, 0x12345678);
            qtest_writel(s, 0xb0400104, 0x87654321);
            for (unsigned c = 0; c < 3; c++) {
                dma_test_config(s, b, c, (c ? 1 : 2) | (2u << 21) | (1u << 19),
                                0x08000088);
                qtest_writel(s, b + 0x200c + c * 32, 0xb0480100 + c * 0x100);
            }
            qtest_writel(s, irq, 0x400 | 60);
            qtest_writel(s, b + 0x201c, 1u << 31);
            qtest_clock_step(s, 20);
            qtest_writel(s, b + 0x203c, 1u << 31);
            qtest_writel(s, b + 0x205c, 1u << 31);
            dma_test_power_input(s, unit, kind, true);
            g_assert_cmphex(qtest_readl(s, b), ==, 0); /* DISS waits. */
            g_assert_cmphex(qtest_read_attrs(s, b + 0x2008, 4, cpu, &value),
                            ==, MEMTX_ERROR); /* Protection already active. */
            qtest_clock_step(s, 59);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
            qtest_clock_step(s, 1);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
            g_assert_cmphex(qtest_readl(s, b), ==, 0);
            qtest_clock_step(s, 20);
            g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0x12345678);
            g_assert_cmphex(qtest_readl(s, b), ==, 2);
            g_assert_true(qtest_readl(s, irq) & (1u << 24));
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0);
            g_assert_cmphex(qtest_readl(s, 0xb0480300), ==, 0);
            dma_test_power_input(s, unit, kind, false);
            g_assert_cmphex(qtest_readl(s, b), ==, 0);
            g_assert_cmpuint(qtest_readl(s, b + 0x201c) & 0x3fff, ==, 1);
            qtest_clock_step(s, 80);
            g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0x87654321);
            g_assert_cmphex(qtest_readl(s, 0xb0480300), ==, 0x12345678);
            qtest_quit(s);
        }
    }
}

static void test_dma_power_edis(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, b, 8);
        dma_test_power_input(s, unit, 0, true);
        dma_test_power_input(s, unit, 1, true);
        g_assert_cmphex(qtest_readl(s, b), ==, 8);
        dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, 0xb0400100, 0x12345678);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        qtest_writeb(s, b, 0); /* Existing high inputs take effect immediately. */
        g_assert_cmphex(qtest_readl(s, b), ==, 2);
        dma_test_power_input(s, unit, 0, false);
        g_assert_cmphex(qtest_readl(s, b), ==, 2);
        qtest_writel(s, b, 1);
        dma_test_power_input(s, unit, 1, false);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        qtest_writeb(s, b, 9); /* EDIS does not mask software DISR. */
        g_assert_cmphex(qtest_readl(s, b), ==, 11);
        qtest_writel(s, b, 8);
        g_assert_cmphex(qtest_readl(s, b), ==, 8);
        dma_test_power_input(s, unit, 0, true);
        qtest_writel(s, b, 0);
        g_assert_cmphex(qtest_readl(s, b), ==, 2);
        qtest_writeb(s, b, 8); /* Masking the held signal wakes the module. */
        g_assert_cmphex(qtest_readl(s, b), ==, 8);
        qtest_system_reset(s);
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        qtest_writel(s, b, 0); /* Reset does not deassert an external input. */
        g_assert_cmphex(qtest_readl(s, b), ==, 2);
        dma_test_power_input(s, unit, 0, false);
        g_assert_cmphex(qtest_readl(s, b), ==, 0);
        qtest_quit(s);
    }
}

static void test_dma_power_cancel(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned kind = 0; kind < 2; kind++) {
            QTestState *s = dma_power_test_init();
            uint64_t b = 0xf4410000 + unit * 0x4000;

            qtest_writel(s, b, 0);
            dma_test_config(s, b, 0, 2 | (2u << 21) | (1u << 19), 0x08000088);
            qtest_writel(s, 0xb0400100, 0x12345678);
            qtest_writel(s, 0xb0400104, 0x87654321);
            qtest_writel(s, b + 0x201c, 1u << 31);
            qtest_clock_step(s, 20);
            dma_test_power_input(s, unit, kind, true);
            qtest_clock_step(s, 20);
            dma_test_power_input(s, unit, kind, false);
            qtest_clock_step(s, 39);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
            qtest_clock_step(s, 1);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
            dma_test_power_input(s, unit, kind, true);
            qtest_writeb(s, b, 8); /* EDIS cancellation retains ME deadline. */
            qtest_clock_step(s, 79);
            g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0);
            qtest_clock_step(s, 1);
            g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0x87654321);
            g_assert_cmphex(qtest_readl(s, b), ==, 8);
            qtest_quit(s);
        }
    }
}

static void test_dma_power_ir(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned kind = 0; kind < 2; kind++) {
            QTestState *s = dma_power_test_init();
            uint64_t b = 0xf4410000 + unit * 0x4000;
            uint64_t src = 0xf4432000 + (280 + unit) * 4;
            uint32_t config = (1u << 23) | ((7 + unit) << 12) | 1;

            qtest_writel(s, b, 0);
            dma_test_config(s, b, 1, 1 | (2u << 21), 0x08000088);
            qtest_writel(s, b + 0x1e04, 1u << 16);
            qtest_writel(s, 0xb0400100, 0x12345678);
            dma_test_power_input(s, unit, kind, true);
            qtest_writel(s, src, config | (1u << 26));
            qtest_clock_step(s, 1000);
            g_assert_true(qtest_readl(s, src) & (1u << 24));
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
            dma_test_power_input(s, unit, kind, false);
            qtest_clock_step(s, 80);
            g_assert_false(qtest_readl(s, src) & (1u << 24));
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
            qtest_clock_step(s, 80);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
            qtest_quit(s);
        }
    }
}

static void test_dma_power_migration(gconstpointer opaque)
{
    unsigned mode = GPOINTER_TO_INT(opaque); /* 0=drain, 1=asleep, 2=legacy */

    if (mode == 2 && !g_getenv("QTEST_QEMU_BINARY_POWER_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_POWER_OLD is required");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-dma-power-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(mode == 2 ? "QTEST_QEMU_BINARY_POWER_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");

    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;

        qtest_writel(from, b, 0);
        dma_test_config(from, b, 0, 2 | (2u << 21) | (1u << 19), 0x08000088);
        qtest_writel(from, b + 0x200c, 0xb0480100 + unit * 0x100);
        qtest_writel(from, b + 0x201c, 1u << 31);
        if (mode != 2) {
            dma_test_power_input(from, unit, unit, true);
        }
    }
    qtest_writel(from, 0xb0400100, 0x12345678);
    qtest_writel(from, 0xb0400104, 0x87654321);
    qtest_clock_set(to, qtest_clock_step(from, mode == 1 ? 80 : 23));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    if (mode != 1) {
        qtest_clock_step(to, 56);
        g_assert_cmphex(qtest_readl(to, 0xb0480100), ==, 0);
        qtest_clock_step(to, 1);
    }
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;

        g_assert_cmphex(qtest_readl(to, b), ==, mode == 2 ? 0 : 2);
        g_assert_cmphex(qtest_readl(to, 0xb0480100 + unit * 0x100), ==, 0x12345678);
    }
    if (mode != 2) {
        qtest_clock_step(to, 1000);
        for (unsigned unit = 0; unit < 2; unit++) {
            g_assert_cmphex(qtest_readl(to, 0xb0480104 + unit * 0x100), ==, 0);
            qtest_writel(to, 0xf4410000 + unit * 0x4000, 0);
            g_assert_cmphex(qtest_readl(to, 0xf4410000 + unit * 0x4000), ==, 2);
            dma_test_power_input(to, unit, unit, false);
        }
    }
    qtest_clock_step(to, 80);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmphex(qtest_readl(to, 0xb0480104 + unit * 0x100), ==, 0x87654321);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static uint32_t clock_protection_read(QTestState *s, unsigned off,
                                      unsigned size, MemTxAttrs attrs)
{
    uint64_t value;

    g_assert_cmphex(qtest_read_attrs(s, 0xf0064000 + off, size, attrs, &value),
                    ==, MEMTX_OK);
    return value;
}

static void test_clock_access_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    const uint64_t b = 0xf0064000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs user = { .requester_id = 0, .pid = 0x81, .user = true };
    MemTxAttrs cs = { .requester_id = 12, .secure = true };

    g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x4c000000);
    g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0x10000003);
    g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 0x1000);
    g_assert_cmphex(clock_protection_read(s, 9, 1, cpu), ==, 0xc0);
    g_assert_cmphex(clock_protection_read(s, 10, 2, cpu), ==, 0xee);
    const unsigned protected[] = { 0x20, 0x24, 0x28, 0x40, 0x60,
                                   0x100, 0x200, 0x300, 0x304, 0x308,
                                   0x380, 0x384, 0x388, 0x400, 0x410,
                                   0x414, 0x420, 0x424, 0x500, 0x504,
                                   0x508, 0x510 };
    for (unsigned i = 0; i < ARRAY_SIZE(protected); i++) {
        g_assert_cmphex(qtest_write_attrs(s, b + protected[i], 4, user, 0),
                        ==, MEMTX_ERROR);
    }
    const unsigned readonly[] = { 8, 0x20c, 0x30c, 0x38c, 0x404, 0x50c, 0x518 };
    for (unsigned i = 0; i < ARRAY_SIZE(readonly); i++) {
        g_assert_cmphex(qtest_write_attrs(s, b + readonly[i], 4, cpu, 0),
                        ==, MEMTX_ERROR);
    }
    g_assert_cmphex(qtest_write_attrs(s, b + 0x60, 4, cpu, 0), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x60, 4, cs, 0), ==, MEMTX_OK);
    g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 0);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x28, 1, cs, 12), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x60, 4, cs, 0x1000), ==, MEMTX_ERROR);
    qtest_writel(s, b + 0x24, 12);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x40, 4, cpu, 0), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0x10000003);
    qtest_quit(s);
}

static void test_clock_prot_owner_widths(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    const uint64_t b = 0xf0064000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs safety = { .requester_id = 1, .pid = 0x81 };

    /* Owner update in the high byte, state update in the low byte. */
    g_assert_cmphex(qtest_write_attrs(s, b + 0x23, 1, cpu, 0xc1), ==, MEMTX_OK);
    g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0x41000000);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x20, 1, cpu, 12), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x500, 4, cpu, 0x55), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x500, 4, safety, 0x55), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x20, 1, safety, 12), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x20, 4, safety, 0xc600000b), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0x41000004);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x500, 4, safety, 0), ==, MEMTX_ERROR);
    g_assert_cmphex(qtest_readl(s, b + 0x500), ==, 0x55);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x20, 1, safety, 9), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x501, 1, safety, 0x12), ==, MEMTX_OK);
    g_assert_cmphex(qtest_readl(s, b + 0x500), ==, 0x0255);
    qtest_quit(s);
}

static void test_clock_apu_vm_prs(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    const uint64_t b = 0xf0064000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs tag3 = { .requester_id = 6, .pid = 0x81 };
    MemTxAttrs vm3 = { .requester_id = 0, .pid = 0x8b };
    MemTxAttrs prs3 = { .requester_id = 0, .pid = 0xb1 };
    uint64_t value;

    qtest_writel(s, b + 0x40, 0x10000001);
    qtest_writel(s, b + 0x48, 0x10000001);
    qtest_writel(s, b + 0x50, 0x00020002); /* VM1 only. */
    qtest_writel(s, b + 0x54, 0x00010001); /* PRS0 only. */
    const MemTxAttrs denied[] = { tag3, vm3, prs3 };
    for (unsigned i = 0; i < ARRAY_SIZE(denied); i++) {
        g_assert_cmphex(qtest_read_attrs(s, b + 0x500, 4, denied[i], &value),
                        ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x500, 4, denied[i], 0x55),
                        ==, MEMTX_ERROR);
        g_assert_cmphex(clock_protection_read(s, 0x40, 4, denied[i]), ==, 0x10000001);
    }
    g_assert_cmphex(qtest_write_attrs(s, b + 0x500, 4, cpu, 0x55), ==, MEMTX_OK);
    g_assert_cmphex(clock_protection_read(s, 0x500, 4, cpu), ==, 0x55);
    vm3.pid &= ~8; /* Invalid VM indication bypasses the VM filter. */
    prs3.pid &= ~0x80;
    g_assert_cmphex(clock_protection_read(s, 0x500, 4, vm3), ==, 0x55);
    g_assert_cmphex(clock_protection_read(s, 0x500, 4, prs3), ==, 0x55);
    qtest_writel(s, b + 0x44, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, b + 0x44), ==, 0xff);
    qtest_writeb(s, b + 0x41, 0xaa);
    g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0x1000aa01);
    qtest_quit(s);
}

static void test_clock_frequency_protection(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    const uint64_t b = 0xf0064000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs user = { .requester_id = 0, .pid = 0x81, .user = true };
    uint32_t before;

    qtest_writel(s, b + 0x200, (1u << 19) | (1u << 16) | 400);
    before = qtest_readl(s, CPU_BASE(0) + 0x20);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x400, 4, user, 0x10002), ==, MEMTX_ERROR);
    qtest_clock_step(s, 160);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20) - before, ==, 8);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x400, 4, cpu, 0x10002), ==, MEMTX_OK);
    before = qtest_readl(s, CPU_BASE(0) + 0x20);
    qtest_clock_step(s, 160);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20) - before, ==, 32);
    qtest_writel(s, b + 0x20, 12);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x400, 4, cpu, 0x10001), ==, MEMTX_ERROR);
    before = qtest_readl(s, CPU_BASE(0) + 0x20);
    qtest_clock_step(s, 160);
    g_assert_cmpuint(qtest_readl(s, CPU_BASE(0) + 0x20) - before, ==, 32);
    g_assert_cmphex(qtest_readl(s, b + 0x400), ==, 0x10002);
    qtest_quit(s);
}

static void test_clock_dma_apu(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    const uint64_t b = 0xf0064000, dma = 0xf4410000;

    qtest_writel(s, dma, 0);
    for (unsigned mode = 0; mode < 3; mode++) {
        bool allow = mode == 2;

        qtest_writel(s, b + 0x500, 0x55);
        qtest_writel(s, b + 0x40, 0x10000003 | ((mode != 1) << 16));
        qtest_writel(s, 0xb0400100, 0xaa);
        dma_test_config(s, dma, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, dma + 0x1030, 0x80000000 | (mode != 0));
        qtest_writel(s, dma + 0x200c, b + 0x500);
        qtest_writel(s, dma + 0x104c, UINT32_MAX);
        qtest_writel(s, dma + 0x201c, 1u << 31);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, b + 0x500), ==, allow ? 0xaa : 0x55);
        g_assert_cmphex(qtest_readl(s, dma + 0x1048), ==, allow ? 0 : 1u << 17);
    }
    qtest_quit(s);
}

static void test_clock_protection_reset(void)
{
    QTestState *s = qtest_init("-machine tc4z -nic none");
    const uint64_t b = 0xf0064000, smm = 0xf0060000;
    MemTxAttrs cs = { .requester_id = 12, .secure = true };

    qtest_writel(s, b + 0x500, 0x55);
    qtest_writel(s, b + 0x400, 0x10002);
    qtest_writel(s, b + 0x40, 1u << 28);
    qtest_writel(s, b + 0x48, 1u << 28);
    qtest_writel(s, b + 0x20, 0xc100000c);
    qtest_writel(s, b + 0x24, 12);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x60, 4, cs, 0), ==, MEMTX_OK);
    g_assert_cmphex(qtest_write_attrs(s, b + 0x28, 1, cs, 12), ==, MEMTX_OK);
    qtest_writel(s, smm + 0x114, 2u << 24);
    qtest_writel(s, smm + 0xc0, 2);
    qtest_qmp_eventwait(s, "RESET");
    g_assert_cmphex(qtest_readl(s, b + 0x20), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x24), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x28), ==, 0x4c000000);
    g_assert_cmphex(qtest_readl(s, b + 0x40), ==, 0x10000003);
    g_assert_cmphex(qtest_readl(s, b + 0x48), ==, UINT32_MAX);
    g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 0x1000);
    g_assert_cmphex(qtest_readl(s, b + 0x500), ==, 0x55);
    g_assert_cmphex(qtest_readl(s, b + 0x400), ==, 0x10002);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, b + 0x500), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x400), ==, 0x10001);
    qtest_quit(s);
}

static void test_clock_protection_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_CLOCK_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_CLOCK_OLD is required");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-clock-prot-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_CLOCK_OLD" : NULL,
                                     "-machine tc4z -nic none", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer");
    const uint64_t b = 0xf0064000;
    MemTxAttrs cpu = { .requester_id = 0, .pid = 0x81 };
    MemTxAttrs cs = { .requester_id = 12, .secure = true };

    qtest_writel(from, b + 0x500, 0x55);
    if (!legacy) {
        qtest_writel(from, b + 0x40, 0x10000001);
        qtest_writel(from, b + 0x50, 0x00020002);
        qtest_writel(from, b + 0x54, 0x00010001);
        qtest_writel(from, b + 0x20, 12);
        qtest_writel(from, b + 0x24, 12);
        g_assert_cmphex(qtest_write_attrs(from, b + 0x60, 4, cs, 0), ==, MEMTX_OK);
        g_assert_cmphex(qtest_write_attrs(from, b + 0x28, 1, cs, 12), ==, MEMTX_OK);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(clock_protection_read(to, 0x500, 4, cpu), ==, 0x55);
    g_assert_cmphex(qtest_readl(to, b + 0x20), ==, legacy ? 0 : 4);
    g_assert_cmphex(qtest_readl(to, b + 0x24), ==, legacy ? 0 : 4);
    g_assert_cmphex(qtest_readl(to, b + 0x28), ==, legacy ? 0x4c000000 : 0x4c000004);
    g_assert_cmphex(qtest_readl(to, b + 0x40), ==, legacy ? 0x10000003 : 0x10000001);
    g_assert_cmphex(qtest_readl(to, b + 0x50), ==, legacy ? 0x00ff00ff : 0x00020002);
    g_assert_cmphex(qtest_readl(to, b + 0x54), ==, legacy ? 0x00ff00ff : 0x00010001);
    g_assert_cmphex(qtest_readl(to, b + 0x60), ==, legacy ? 0x1000 : 0);
    g_assert_cmphex(qtest_write_attrs(to, b + 0x500, 4, cpu, 0xaa),
                    ==, legacy ? MEMTX_OK : MEMTX_ERROR);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void dma_test_suspend(QTestState *s, unsigned unit, bool request)
{
    g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", unit);

    qtest_set_irq_in(s, path, "channel-suspend", 0, request);
}

static void test_dma_suspend_boundary(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000 + unit * 0x4000;
        g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", unit);

        qtest_irq_intercept_out_named(s, path, "suspend-ack");
        qtest_writel(s, b, 0);
        qtest_writel(s, 0xb0400100, 0x12345678);
        qtest_writel(s, 0xb0400104, 0x87654321);
        for (unsigned c = 0; c < 3; c++) {
            dma_test_config(s, b, c, 2 | (2u << 21) | (1u << 19), 0x08000088);
            qtest_writel(s, b + 0x200c + c * 32, 0xb0480100 + c * 0x100);
            qtest_writel(s, b + 0x1a00 + c * 4, 1);
        }
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_clock_step(s, 20);
        qtest_writel(s, b + 0x203c, 1u << 31);
        qtest_writel(s, b + 0x205c, 1u << 31);
        dma_test_suspend(s, unit, true);
        g_assert_false(qtest_get_irq(s, 0));
        g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x1c04), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x1c08), ==, 1);
        qtest_clock_step(s, 60);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 1);
        g_assert_false(qtest_get_irq(s, 0));
        qtest_clock_step(s, 20);
        g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, b + 0x1c04), ==, 1);
        g_assert_true(qtest_get_irq(s, 0));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0xb0480204), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0xb0480300), ==, 0);
        g_assert_cmpuint(qtest_readl(s, b + 0x201c) & 0x3fff, ==, 1);
        dma_test_suspend(s, unit, false);
        g_assert_false(qtest_get_irq(s, 0));
        qtest_clock_step(s, 80);
        /* Priority selects channels 2 and 1 before the waiting channel 0. */
        g_assert_cmphex(qtest_readl(s, 0xb0480300), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, 0xb0480204), ==, 0x87654321);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0x87654321);
        g_assert_cmphex(qtest_readl(s, 0xb0480304), ==, 0x87654321);
        qtest_quit(s);
    }
}

static void test_dma_suspend_selective(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, b, 0);
        qtest_writel(s, 0xb0400100, 0x12345678);
        qtest_writel(s, 0xb0400104, 0x87654321);
        for (unsigned c = 0; c < 2; c++) {
            dma_test_config(s, b, c, 2 | (2u << 21) | (1u << 19), 0x08000088);
            qtest_writel(s, b + 0x200c + c * 32, 0xb0480100 + c * 0x100);
        }
        qtest_writel(s, b + 0x1a00, 1);
        dma_test_suspend(s, unit, true);
        g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 1);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_writel(s, b + 0x203c, 1u << 31);
        uint32_t timestamp = qtest_readl(s, b + 0x80);
        qtest_clock_step(s, 80);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, 0xb0480204), ==, 0x87654321);
        g_assert_cmpuint(qtest_readl(s, b + 0x80) - timestamp, ==, 8);
        qtest_writeb(s, b + 0x1a00, 0); /* Software override of held REQ. */
        g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 0);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0x87654321);
        qtest_quit(s);
    }
}

static void test_dma_suspend_edit(void)
{
    QTestState *s = dma_power_test_init();
    uint64_t b = 0xf4410000;

    qtest_writel(s, b, 0);
    qtest_writel(s, 0xb0400100, 0x12345678);
    qtest_writel(s, 0xb0400200, 0x87654321);
    dma_test_config(s, b, 0, 2 | (2u << 21) | (1u << 19), 0x08000088);
    qtest_writel(s, b + 0x1a00, 1);
    qtest_writel(s, b + 0x201c, 1u << 31);
    dma_test_suspend(s, 0, true);
    qtest_clock_step(s, 80);
    g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
    qtest_writel(s, b + 0x2008, 0xb0400200);
    qtest_writel(s, b + 0x200c, 0xb0480300);
    g_assert_cmphex(qtest_readl(s, b + 0x2008), ==, 0xb0400200);
    g_assert_cmphex(qtest_readl(s, b + 0x200c), ==, 0xb0480300);
    g_assert_cmpuint(qtest_readl(s, b + 0x201c) & 0x3fff, ==, 1);
    dma_test_suspend(s, 0, false);
    qtest_clock_step(s, 80);
    g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xb0480300), ==, 0x87654321);
    g_assert_cmpuint(qtest_readl(s, b + 0x201c) & 0x3fff, ==, 0);
    qtest_quit(s);
}

static void test_dma_suspend_cancel(void)
{
    for (unsigned software = 0; software < 2; software++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000;

        qtest_writel(s, b, 0);
        qtest_writel(s, 0xb0400100, 0x12345678);
        dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x1a00, 1);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_clock_step(s, 20);
        dma_test_suspend(s, 0, true);
        qtest_clock_step(s, 20);
        if (software) {
            qtest_writeb(s, b + 0x1a00, 0);
        } else {
            dma_test_suspend(s, 0, false);
        }
        qtest_clock_step(s, 39);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 0);
        qtest_quit(s);
    }
}

static void test_dma_suspend_application_reset(void)
{
    QTestState *s = dma_power_test_init();
    uint64_t b = 0xf4410000, smm = 0xf0060000;

    qtest_set_irq_in(s, "/machine/soc/smm", "ocds-enable", 0, 1);

    qtest_writel(s, b, 0);
    dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
    qtest_writel(s, b + 4, 0xc009); /* TG_P write-enable strobe. */
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x4009);
    qtest_writel(s, b + 0x1a00, 1);
    dma_test_suspend(s, 0, true);
    qtest_writel(s, smm + 0x114, 2u << 24);
    qtest_writel(s, smm + 0xc0, 2);
    qtest_qmp_eventwait(s, "RESET");
    qtest_writel(s, b, 0);
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x4009);
    g_assert_cmphex(qtest_readl(s, b + 0x1a00), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x1800), ==, 0);
    dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
    qtest_writel(s, 0xb0400100, 0x12345678);
    qtest_writel(s, b + 0x201c, 1u << 31);
    qtest_clock_step(s, 160);
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
    dma_test_suspend(s, 0, false);
    qtest_clock_step(s, 80);
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
    qtest_quit(s);
}

static void test_dma_suspend_migration(gconstpointer opaque)
{
    unsigned mode = GPOINTER_TO_INT(opaque);
    bool legacy = mode == 2;
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_SUSPEND_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_SUSPEND_OLD is required");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-suspend-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_SUSPEND_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    uint64_t b = 0xf4410000;

    qtest_writel(from, b, 0);
    qtest_writel(from, 0xb0400100, 0x12345678);
    qtest_writel(from, 0xb0400104, 0x87654321);
    dma_test_config(from, b, 0, 2 | (2u << 21) | (1u << 19), 0x08000088);
    qtest_writel(from, b + 0x1a00, 1);
    qtest_writel(from, b + 0x201c, 1u << 31);
    if (!legacy) {
        dma_test_suspend(from, 0, true);
    }
    qtest_clock_set(to, qtest_clock_step(from, mode == 1 ? 80 : 30));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_readl(to, b + 0x1a00), ==, 1);
    if (mode != 1) {
        qtest_clock_step(to, 49);
        g_assert_cmphex(qtest_readl(to, 0xb0480100), ==, 0);
        qtest_clock_step(to, 1);
    }
    g_assert_cmphex(qtest_readl(to, 0xb0480100), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(to, b + 0x1c00), ==, !legacy);
    qtest_clock_step(to, 80);
    g_assert_cmphex(qtest_readl(to, 0xb0480104), ==, legacy ? 0x87654321 : 0);
    if (!legacy) {
        dma_test_suspend(to, 0, false);
        qtest_clock_step(to, 80);
        g_assert_cmphex(qtest_readl(to, 0xb0480104), ==, 0x87654321);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void test_dma_suspend_controls(void)
{
    for (unsigned reset = 0; reset < 2; reset++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000;

        qtest_writel(s, b, 0);
        qtest_writel(s, 0xb0400100, 0x12345678);
        dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x1a00, 1);
        dma_test_suspend(s, 0, true);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_writel(s, b + 0x1e00, reset ? 1 : 1u << 8);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        if (reset) {
            g_assert_cmphex(qtest_readl(s, b + 0x1e00) & 0x309, ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x2008), ==, 0);
            dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
            qtest_writel(s, b + 0x201c, 1u << 31);
        } else {
            g_assert_cmphex(qtest_readl(s, b + 0x1e00) & 0x308, ==, 0x308);
            qtest_writel(s, b + 0x1e00, 1u << 24);
        }
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        /* CLC gating does not lose the pending channel or suspend input. */
        qtest_writel(s, b, 1);
        qtest_clock_step(s, 80);
        qtest_writel(s, b, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x1c00), ==, 1);
        dma_test_suspend(s, 0, false);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        qtest_quit(s);
    }
}

static void test_dma_clock_progress_gate(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000 + unit * 0x4000;

        qtest_writel(s, b, 0);
        qtest_writel(s, 0xb0400100, 0x12345678);
        dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_clock_step(s, 17); /* 1.7 of eight 100 MHz cycles. */
        qtest_writel(s, 0xf0064400, 0x10000); /* Unpowered SYSPLL. */
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        qtest_writel(s, 0xf0064400, 0x10001);
        qtest_clock_step(s, 62);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        qtest_quit(s);
    }
}

static void test_dma_clock_progress_rate(void)
{
    for (unsigned faster = 0; faster < 2; faster++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000;

        qtest_writel(s, b, 0);
        qtest_writel(s, 0xb0400100, 0x12345678);
        qtest_writel(s, 0xf0064200, (1u << 19) | (1u << 16) | 400);
        dma_test_config(s, b, 0, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x201c, 1u << 31);
        qtest_clock_step(s, 17);
        if (faster) {
            qtest_writel(s, 0xf0064400, 0x10002); /* 400 MHz: 6.3 cycles -> 15.75 ns. */
        } else {
            qtest_writel(s, 0xf0064410, 0x02112102); /* 50 MHz: 6.3 cycles -> 126 ns. */
        }
        qtest_clock_step(s, faster ? 15 : 125);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        qtest_quit(s);
    }
}

static void test_dma_clock_progress_engines(void)
{
    QTestState *s = dma_power_test_init();
    uint64_t b = 0xf4410000;

    qtest_writel(s, b, 0);
    qtest_writel(s, 0xb0400100, 0x12345678);
    for (unsigned c = 0; c < 2; c++) {
        dma_test_config(s, b, c, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x200c + c * 32, 0xb0480100 + c * 0x100);
    }
    qtest_writel(s, b + 0x201c, 1u << 31);
    qtest_clock_step(s, 20);
    qtest_writel(s, b + 0x203c, 1u << 31);
    qtest_clock_step(s, 17);
    qtest_writel(s, 0xf0064400, 0x10000);
    qtest_clock_step(s, 1000);
    qtest_writel(s, 0xf0064400, 0x10001);
    qtest_clock_step(s, 42);
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0);
    qtest_clock_step(s, 19);
    g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0xb0480200), ==, 0x12345678);
    qtest_quit(s);
}

static void test_dma_clock_progress_control(void)
{
    QTestState *s = dma_power_test_init();
    uint64_t b = 0xf4410000, src = 0xf4432000 + 280 * 4;

    qtest_writel(s, b, 0);
    qtest_writel(s, 0xb0400100, 0x12345678);
    dma_test_config(s, b, 1, 1 | (2u << 21), 0x08000088);
    qtest_writel(s, b + 0x1e04, 1u << 16);
    qtest_writel(s, src, (1u << 23) | (7u << 12) | 1); /* DMA0, channel 1. */
    qtest_writel(s, src, qtest_readl(s, src) | (1u << 26));
    qtest_clock_step(s, 17);
    qtest_writel(s, 0xf0064400, 0x10000);
    qtest_clock_step(s, 1000);
    g_assert_true(qtest_readl(s, src) & (1u << 24));
    qtest_writel(s, 0xf0064400, 0x10001);
    qtest_clock_step(s, 62);
    g_assert_true(qtest_readl(s, src) & (1u << 24));
    qtest_clock_step(s, 1);
    g_assert_false(qtest_readl(s, src) & (1u << 24));
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
    qtest_clock_step(s, 79);
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
    qtest_quit(s);
}

static void test_dma_clock_progress_migration(gconstpointer opaque)
{
    unsigned mode = GPOINTER_TO_INT(opaque);
    bool legacy = mode >= 3, gated = mode == 1 || mode == 4;
    const char *old = gated ? "QTEST_QEMU_BINARY_PROGRESS_GATED_OLD" :
                              "QTEST_QEMU_BINARY_PROGRESS_OLD";
    if (legacy && !g_getenv(old)) {
        g_test_skip(gated ?
            "QTEST_QEMU_BINARY_PROGRESS_GATED_OLD is required" :
            "QTEST_QEMU_BINARY_PROGRESS_OLD is required");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-dma-phase-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? old : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    uint64_t b = 0xf4410000;

    qtest_writel(from, b, 0);
    qtest_writel(from, 0xb0400100, 0x12345678);
    dma_test_config(from, b, 0, 1 | (2u << 21), 0x08000088);
    qtest_writel(from, b + 0x201c, 1u << 31);
    int64_t now = qtest_clock_step(from, 17);
    if (gated) {
        qtest_writel(from, 0xf0064400, 0x10000);
    } else if (mode == 2) {
        qtest_writel(from, 0xf0064410, 0x02112102);
    }
    qtest_clock_set(to, now);
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    unsigned remaining;
    if (gated) {
        qtest_clock_step(to, 1000);
        g_assert_cmphex(qtest_readl(to, 0xb0480100), ==, 0);
        qtest_writel(to, 0xf0064400, 0x10001);
        remaining = legacy ? 80 : 63;
    } else {
        /* A post-migration rate change exercises restored fractional state,
         * rather than just waiting for the migrated deadline to expire. */
        qtest_writel(to, 0xf0064410, mode == 2 ? 0x02111102 : 0x02112102);
        remaining = mode == 2 ? 63 : 126;
    }
    qtest_clock_step(to, remaining - 1);
    g_assert_cmphex(qtest_readl(to, 0xb0480100), ==, 0);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, 0xb0480100), ==, 0x12345678);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void dma_test_me_enable(QTestState *s, unsigned unit, bool enabled)
{
    g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", unit);
    qtest_set_irq_in(s, path, "me-ocds-enable", 0, enabled);
}

static void test_dma_me_debug_access(void)
{
    static const unsigned offsets[] = {0x10,0x60,0x64,0x68,0x6c,0x70,0x74,0x78,0x7c};
    MemTxAttrs user = { .requester_id = 39, .user = 1, .secure = 1 };
    for (unsigned unit = 0; unit < 2; unit++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000 + unit * 0x4000, value;
        qtest_writel(s, b, 0);
        for (unsigned enabled = 0; enabled < 2; enabled++) {
            if (enabled) {
                dma_test_me_enable(s, unit, true);
            }
            for (unsigned me = 0; me < 2; me++) {
                for (unsigned i = 0; i < G_N_ELEMENTS(offsets); i++) {
                    uint64_t a = b + 0x400 + me * 0x200 + offsets[i];
                    for (unsigned size = 1; size <= 4; size *= 2) {
                        for (unsigned byte = 0; byte < 4; byte += size) {
                            g_assert_cmphex(qtest_read_attrs(s, a + byte, size, user, &value),
                                            ==, enabled ? MEMTX_OK : MEMTX_ERROR);
                            if (enabled) {
                                g_assert_cmphex(value, ==, 0);
                            }
                            g_assert_cmphex(qtest_write_attrs(s, a + byte, size, user,
                                                             0xffffffff), ==, MEMTX_ERROR);
                        }
                    }
                }
            }
        }
        qtest_writel(s, b, 1);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x610, 4, user, &value), ==, MEMTX_ERROR);
        qtest_writel(s, b, 0);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x610, 4, user, &value), ==, MEMTX_OK);
        dma_test_me_enable(s, unit, false);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x610, 4, user, &value), ==, MEMTX_ERROR);
        qtest_quit(s);
    }
}

static void test_dma_me_debug_views(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000 + unit * 0x4000, tcs = b + 0x2060;
        qtest_writel(s, b, 0);
        dma_test_me_enable(s, unit, true);
        qtest_writel(s, 0xb0400100, 0x12345678);
        qtest_writel(s, 0xb0400104, 0x87654321);
        dma_test_config(s, b, 3, 2 | (2u << 21), 0x08000088);
        qtest_writel(s, tcs + 0x18, 0xb0400200);
        qtest_writel(s, tcs + 0x1c, 1u << 31);
        g_assert_cmphex(qtest_readl(s, b + 0x610), ==, 3u << 16);
        g_assert_cmphex(qtest_readb(s, b + 0x612), ==, 3);
        for (unsigned i = 0; i < 8; i++) {
            g_assert_cmphex(qtest_readl(s, b + 0x660 + i * 4), ==,
                            qtest_readl(s, tcs + i * 4));
        }
        qtest_clock_step(s, 79);
        g_assert_cmphex(qtest_readl(s, b + 0x67c) & 0x3fff, ==, 2);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, b + 0x610), ==, 3u << 16);
        for (unsigned i = 0; i < 8; i++) {
            g_assert_cmphex(qtest_readl(s, b + 0x660 + i * 4), ==,
                            qtest_readl(s, tcs + i * 4));
        }
        g_assert_cmphex(qtest_readl(s, b + 0x668), ==, 0xb0400104);
        g_assert_cmphex(qtest_readl(s, b + 0x67c) & 0x3fff, ==, 1);
        /* DMARAM edits do not retroactively change the last ME snapshot. */
        qtest_writel(s, tcs + 0x18, 0xb0400300);
        g_assert_cmphex(qtest_readl(s, b + 0x678), ==, 0xb0400200);
        qtest_writel(s, tcs + 0x1c, 1u << 31);
        g_assert_cmphex(qtest_readl(s, b + 0x678), ==, 0xb0400300);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0x87654321);
        g_assert_cmphex(qtest_readl(s, b + 0x67c) & 0x3fff, ==, 0);
        qtest_quit(s);
    }
}

static void test_dma_me_debug_dual(void)
{
    QTestState *s = dma_power_test_init();
    uint64_t b = 0xf4410000;
    qtest_writel(s, b, 0);
    dma_test_me_enable(s, 0, true);
    qtest_writel(s, 0xf0064400, 0x10000);
    qtest_writel(s, 0xb0400100, 0x12345678);
    for (unsigned c = 1; c <= 6; c += 5) {
        dma_test_config(s, b, c, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x200c + c * 32, 0xb0480100 + c * 4);
        qtest_writel(s, b + 0x201c + c * 32, 1u << 31);
    }
    qtest_writel(s, 0xf0064400, 0x10001);
    g_assert_cmphex(qtest_readl(s, b + 0x610), ==, 6u << 16);
    g_assert_cmphex(qtest_readl(s, b + 0x410), ==, 1u << 16);
    g_assert_cmphex(qtest_readl(s, b + 0x66c), ==, 0xb0480118);
    g_assert_cmphex(qtest_readl(s, b + 0x46c), ==, 0xb0480104);
    qtest_clock_step(s, 17);
    qtest_writel(s, 0xf0064400, 0x10000);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, b + 0x67c) & 0x3fff, ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x47c) & 0x3fff, ==, 1);
    qtest_writel(s, 0xf0064400, 0x10001);
    qtest_clock_step(s, 63);
    g_assert_cmphex(qtest_readl(s, 0xb0480118), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, 0xb0480104), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, b + 0x67c) & 0x3fff, ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0x47c) & 0x3fff, ==, 0);
    qtest_quit(s);
}

static void test_dma_me_debug_self_read(void)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000 + unit * 0x4000;
        qtest_writel(s, b, 0);
        dma_test_me_enable(s, unit, true);
        dma_test_config(s, b, 5, 1 | (2u << 21), 0x08000088);
        qtest_writel(s, b + 0x20a8, b + 0x610);
        qtest_writel(s, b + 0x20bc, 1u << 31);
        g_assert_cmphex(qtest_readl(s, b + 0x610), ==, 5u << 16);
        qtest_clock_step(s, 80);
        /* Read-move status is visible inside the actual bus transaction. */
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, (5u << 16) | 1);
        g_assert_cmphex(qtest_readl(s, b + 0x610), ==, 5u << 16);
        g_assert_cmphex(qtest_readl(s, b + 0x668), ==, b + 0x614);
        qtest_quit(s);
    }
}

static void test_dma_me_debug_buffer(void)
{
    for (unsigned dest = 0; dest < 2; dest++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = 0xf4410000;
        qtest_writel(s, b, 0);
        dma_test_me_enable(s, 0, true);
        dma_test_config(s, b, 0, 2 | (2u << 21), ((8u + dest * 2) << 16) | 0x88);
        qtest_writel(s, b + 0x2018, 0xb0400200);
        qtest_writel(s, 0xb0400100, 0x12345678);
        qtest_writel(s, 0xb0400200, 0xabcdef01);
        qtest_writel(s, b + 0x201c, 1u << 24); /* Software buffer switch. */
        qtest_writel(s, b + 0x201c, 1u << 31);
        g_assert_cmphex(qtest_readl(s, b + 0x67c) & (1u << 22), ==, 1u << 22);
        g_assert_cmphex(qtest_readl(s, b + (dest ? 0x66c : 0x668)), ==, 0xb0400200);
        qtest_clock_step(s, 80);
        g_assert_cmphex(qtest_readl(s, dest ? 0xb0400200 : 0xb0480100), ==,
                        dest ? 0x12345678 : 0xabcdef01);
        g_assert_cmphex(qtest_readl(s, b + (dest ? 0x66c : 0x668)), ==, 0xb0400204);
        qtest_quit(s);
    }
}

static void test_dma_me_debug_reset(void)
{
    QTestState *s = dma_power_test_init();
    uint64_t b = 0xf4410000;
    qtest_writel(s, b, 0);
    dma_test_me_enable(s, 0, true);
    dma_test_config(s, b, 3, 1 | (2u << 21), 0x08000088);
    qtest_writel(s, b + 0x207c, 1u << 31);
    g_assert_cmphex(qtest_readl(s, b + 0x610), ==, 3u << 16);
    qtest_writel(s, 0xf0060114, 2u << 24);
    qtest_writel(s, 0xf00600c0, 2);
    qtest_qmp_eventwait(s, "RESET");
    qtest_writel(s, b, 0);
    /* The external enable level survives module reset; the view clears. */
    uint64_t value;
    g_assert_cmphex(qtest_read_attrs(s, b + 0x610, 4, MEMTXATTRS_UNSPECIFIED,
                                    &value), ==, MEMTX_OK);
    g_assert_cmphex(value, ==, 0);
    for (unsigned i = 0; i < 8; i++) {
        g_assert_cmphex(qtest_readl(s, b + 0x660 + i * 4), ==, 0);
    }
    qtest_quit(s);
}

static void test_dma_me_debug_migration(gconstpointer opaque)
{
    unsigned mode = GPOINTER_TO_INT(opaque);
    bool legacy = mode == 3;
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_ME_DEBUG_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_ME_DEBUG_OLD is required");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-me-debug-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_ME_DEBUG_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    uint64_t b = 0xf4410000, value;
    qtest_writel(from, b, 0);
    qtest_writel(from, 0xb0400100, 0x12345678);
    dma_test_config(from, b, 3, 2 | (2u << 21), 0x08000088);
    if (!legacy) {
        dma_test_me_enable(from, 0, mode != 2);
    }
    qtest_writel(from, b + 0x207c, 1u << 31);
    qtest_clock_set(to, qtest_clock_step(from, mode == 1 || mode == 2 ? 80 : 17));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    g_assert_cmphex(qtest_read_attrs(to, b + 0x610, 4, MEMTXATTRS_UNSPECIFIED, &value),
                    ==, legacy || mode == 2 ? MEMTX_ERROR : MEMTX_OK);
    dma_test_me_enable(to, 0, true);
    g_assert_cmphex(qtest_readl(to, b + 0x610), ==, 3u << 16);
    g_assert_cmphex(qtest_readl(to, b + 0x668), ==,
                    mode == 1 || mode == 2 ? 0xb0400104 : 0xb0400100);
    if (mode == 0 || legacy) {
        qtest_clock_step(to, 63);
    }
    g_assert_cmphex(qtest_readl(to, 0xb0480100), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(to, b + 0x668), ==, 0xb0400104);
    g_assert_cmphex(qtest_readl(to, b + 0x67c) & 0x3fff, ==, 1);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

/* Table 644 reset domains, selected by SMM 37.3.4 and OSTATE.OEN. */
static void dma_debug_reset_oen(QTestState *s, bool enabled)
{
    qtest_set_irq_in(s, "/machine/soc/smm", "ocds-enable", 0, enabled);
}

static void dma_debug_reset_request(QTestState *s, bool application)
{
    qtest_writel(s, 0xf0060110, 1);
    qtest_writel(s, 0xf0060114, (application ? 2u : 1u) << 24);
    qtest_writel(s, 0xf00600c0, 2);
    qtest_qmp_eventwait(s, "RESET");
}

static void dma_debug_reset_setup(QTestState *s, bool enabled, bool active)
{
    if (enabled) {
        dma_debug_reset_oen(s, true);
    }
    qtest_writel(s, 0xf0064410,
        (qtest_readl(s, 0xf0064410) & ~0x1f000000u) | (2u << 24));
    qtest_writel(s, 0xb0400100, 0x12345678);
    qtest_writel(s, 0xf0064400, 0x10000);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        qtest_writel(s, b, 0);
        qtest_writel(s, b + 4, 0xc009);
        qtest_writel(s, b + 0x8c, 0x12000000);
        qtest_writel(s, b + 0x80, 1000 + unit * 1000);
        qtest_writel(s, b + 0x1030, 0x80000000);
        for (unsigned c = 0; c < (unit ? 64 : 128); c++) {
            /* SUSENR is writable only for a channel assigned to an RP. */
            g_assert_cmphex(qtest_write_attrs(s, b + 0x1800 + c * 4, 4,
                                            MEMTXATTRS_UNSPECIFIED, 0x10), ==, MEMTX_OK);
            g_assert_cmphex(qtest_write_attrs(s, b + 0x1a00 + c * 4, 4,
                                            MEMTXATTRS_UNSPECIFIED, c % 3 == 1), ==, MEMTX_OK);
            g_assert_cmphex(qtest_readl(s, b + 0x1a00 + c * 4), ==, c % 3 == 1);
        }
        for (unsigned c = 1; active && c <= 6; c += 5) {
            uint64_t dst = 0xb0480100 + unit * 0x100 + c * 4;
            qtest_writel(s, dst, 0);
            dma_test_config(s, b, c, 1 | (2u << 21), 0x08000088);
            qtest_writel(s, b + 0x200c + c * 32, dst);
            qtest_writel(s, b + 0x201c + c * 32, 1u << 31);
        }
    }
    qtest_writel(s, 0xf0064400, 0x10001);
    qtest_clock_step(s, 17);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", unit);
        uint64_t b = 0xf4410000 + unit * 0x4000;
        if (enabled && active) {
            g_assert_cmphex(qtest_readl(s, b + 0x410), ==, 1u << 16);
            g_assert_cmphex(qtest_readl(s, b + 0x610), ==, 6u << 16);
        }
        qtest_set_irq_in(s, path, "time-suspend", 0, 1);
        dma_test_suspend(s, unit, true);
    }
}

static void dma_debug_reset_check(QTestState *s, bool retain, bool oen,
                                  uint32_t expected_time)
{
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000, value;
        g_assert_cmphex(qtest_readl(s, b), ==, 3);
        g_assert_cmphex(qtest_readl(s, b + 4), ==, retain ? 0x4009 : 0);
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==,
                        retain ? (oen ? 0x22000000 : 0x02000000) : 0);
        qtest_writel(s, b, 0);
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==,
                         expected_time ? expected_time + unit * 1000 : 0);
        for (unsigned c = 0; c < (unit ? 64 : 128); c++) {
            uint32_t expected = retain && c % 3 == 1;
            g_assert_cmphex(qtest_readl(s, b + 0x1a00 + c * 4), ==, expected);
            g_assert_cmphex(qtest_readl(s, b + 0x1c00 + c * 4), ==, expected);
            g_assert_cmphex(qtest_readl(s, b + 0x1800 + c * 4), ==, 0);
            g_assert_cmphex(qtest_readl(s, b + 0x1e00 + c * 4), ==, 0);
            for (unsigned i = 0; i < 8; i++) {
                g_assert_cmphex(qtest_readl(s, b + 0x2000 + c * 32 + i * 4), ==, 0);
            }
        }
        g_assert_cmphex(qtest_readl(s, b + 0x1000), ==, 0x10000003);
        g_assert_cmphex(qtest_readl(s, b + 0x1030), ==, 1);
        for (unsigned me = 0; me < 2; me++) {
            uint64_t reg = b + 0x410 + me * 0x200;
            g_assert_cmphex(qtest_read_attrs(s, reg, 4, MEMTXATTRS_UNSPECIFIED,
                                            &value), ==, oen ? MEMTX_OK : MEMTX_ERROR);
            if (oen) {
                g_assert_cmphex(value, ==, 0);
                for (unsigned i = 0; i < 8; i++) {
                    g_assert_cmphex(qtest_readl(s, reg + 0x50 + i * 4), ==, 0);
                }
            }
        }
    }
}

static void test_dma_debug_reset_domains(gconstpointer opaque)
{
    unsigned mode = GPOINTER_TO_INT(opaque);
    bool application = !(mode & 1), oen = mode >= 2, cold = mode == 4;
    QTestState *s = dma_power_test_init();
    dma_debug_reset_setup(s, oen, mode == 5 || mode == 6);
    if (mode == 6) {
        qtest_writel(s, 0xf0064400, 0x10000);
        qtest_writel(s, 0xf0064410, qtest_readl(s, 0xf0064410) & ~0x1f000000u);
        qtest_clock_step(s, 1000);
    }
    if (mode == 7) {
        for (unsigned unit = 0; unit < 2; unit++) {
            qtest_writel(s, 0xf4410000 + unit * 0x4000, 1);
        }
    }
    if (cold) {
        qtest_system_reset(s);
    } else {
        dma_debug_reset_request(s, application);
    }
    dma_debug_reset_check(s, oen && !cold, oen && !cold,
                          application && !cold ? 1000 : 0);
    g_assert_cmphex(qtest_readl(s, 0xf0060104), ==,
                    cold ? 4 : (application ? 0x20 : 0x10) | (oen ? 0 : 0x40));
    g_assert_cmphex(qtest_readl(s, 0xf0060108), ==,
                    cold ? 4 : application ? 0x20 : 0x10);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", unit);
        qtest_set_irq_in(s, path, "time-suspend", 0, 0);
        dma_test_suspend(s, unit, false);
    }
    qtest_writel(s, 0xf0064400, 0x10001);
    qtest_writel(s, 0xf0064410,
        (qtest_readl(s, 0xf0064410) & ~0x1f000000u) | (2u << 24));
    qtest_clock_step(s, 3);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmpuint(qtest_readl(s, 0xf4410080 + unit * 0x4000), ==,
                         application && !cold ? 1001 + unit * 1000 : 0);
    }
    qtest_clock_step(s, 1000);
    if (mode == 5 || mode == 6) {
        for (unsigned unit = 0; unit < 2; unit++) {
            g_assert_cmphex(qtest_readl(s, 0xb0480104 + unit * 0x100), ==, 0);
            g_assert_cmphex(qtest_readl(s, 0xb0480118 + unit * 0x100), ==, 0);
        }
    }
    /* Retention selectors must be lowered after the warm-reset hold phase. */
    qtest_system_reset(s);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000, value;
        g_assert_cmphex(qtest_readl(s, b + 4), ==, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0);
        qtest_writel(s, b, 0);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x610, 4,
                                        MEMTXATTRS_UNSPECIFIED, &value), ==, MEMTX_ERROR);
    }
    qtest_quit(s);
}

static void test_dma_debug_reset_enable_transition(void)
{
    QTestState *s = dma_time_ocds_init();
    for (unsigned unit = 0; unit < 2; unit++) {
        g_autofree char *path = g_strdup_printf("/machine/soc/dma%u", unit);
        qtest_writel(s, 0xf441008c + unit * 0x4000, 0x12000000);
        qtest_set_irq_in(s, path, "time-suspend", 0, 1);
    }
    qtest_clock_step(s, 17);
    dma_debug_reset_oen(s, true);
    qtest_clock_step(s, 1000);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmpuint(qtest_readl(s, 0xf4410080 + unit * 0x4000), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0xf441008c + unit * 0x4000), ==, 0x22000000);
    }
    dma_debug_reset_oen(s, false);
    qtest_clock_step(s, 2);
    for (unsigned unit = 0; unit < 2; unit++) {
        g_assert_cmpuint(qtest_readl(s, 0xf4410080 + unit * 0x4000), ==, 0);
    }
    qtest_clock_step(s, 1);
    dma_debug_reset_request(s, true);
    for (unsigned unit = 0; unit < 2; unit++) {
        uint64_t b = 0xf4410000 + unit * 0x4000;
        g_assert_cmphex(qtest_readl(s, b + 0x8c), ==, 0);
        qtest_writel(s, b, 0);
        g_assert_cmpuint(qtest_readl(s, b + 0x80), ==, 1);
    }
    g_assert_cmphex(qtest_readl(s, 0xf0060104), ==, 0x60);
    qtest_quit(s);
}

static void test_dma_debug_reset_migration(gconstpointer opaque)
{
    unsigned mode = GPOINTER_TO_INT(opaque);
    bool legacy = mode == 2, enabled = mode == 0;
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_DEBUG_RESET_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_DEBUG_RESET_OLD is required");
        return;
    }
    g_autofree char *directory = g_dir_make_tmp("tc4z-debug-reset-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(directory, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_DEBUG_RESET_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    dma_debug_reset_setup(from, enabled, true);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    dma_debug_reset_request(to, true);
    dma_debug_reset_check(to, enabled, enabled, 1000);
    g_assert_cmphex(qtest_readl(to, 0xf0060104), ==, enabled ? 0x20 : 0x60);
    if (enabled) {
        /* SMM's OEN state, not only the DMA's input levels, must migrate. */
        dma_debug_reset_request(to, false);
        dma_debug_reset_check(to, true, true, 0);
    }
    qtest_system_reset(to);
    dma_debug_reset_request(to, true);
    g_assert_cmphex(qtest_readl(to, 0xf0060104), ==, 0x60);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(directory);
}

static void can_ram_apu_range(QTestState *s, unsigned module, unsigned node,
                              uint32_t start, uint32_t end)
{
    uint64_t p = CAN_BASE(module) + 0x100 + node * 0x400;
    qtest_writel(s, p + 0x20, start);
    qtest_writel(s, p + 0x24, end);
    g_assert_cmphex(qtest_readl(s, p + 0x20), ==, start & 0xfffc);
    g_assert_cmphex(qtest_readl(s, p + 0x24), ==, end & 0xfffc);
}

static void test_can_ram_apu_access(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned module = 0; module < 5; module++) {
        can_enable(s, module);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t p = CAN_BASE(module) + 0x100 + node * 0x400;
            unsigned start = 0x200 + node * 0x100;
            uint64_t address = CAN_RAM(module) + start, value;
            can_ram_apu_range(s, module, node, start, start + 12);
            qtest_writel(s, address, 0x12345678);
            for (unsigned tag = 0; tag < 40; tag++) {
                MemTxAttrs attrs = { .requester_id = tag, .user = tag & 1 };
                bool allow_read = tag % 3 == 1, allow_write = tag % 3 == 2;
                /* Preserve the debug reader/writer for the no-side-effect check. */
                uint32_t low_read = 1u << 28, high_read = 0;
                uint32_t low_write = 1u << 28, high_write = 0;
                if (allow_read) {
                    if (tag < 32) { low_read |= 1u << tag; }
                    else { high_read |= 1u << (tag - 32); }
                }
                if (allow_write) {
                    if (tag < 32) { low_write |= 1u << tag; }
                    else { high_write |= 1u << (tag - 32); }
                }
                if (tag == 28) { allow_read = allow_write = true; }
                qtest_writel(s, p, low_write);
                qtest_writel(s, p + 4, high_write);
                qtest_writel(s, p + 8, low_read);
                qtest_writel(s, p + 12, high_read);
                qtest_writel(s, address, 0x12345678);
                g_assert_cmphex(qtest_read_attrs(s, address, 4, attrs, &value),
                                ==, allow_read ? MEMTX_OK : MEMTX_ERROR);
                if (allow_read) { g_assert_cmphex(value, ==, 0x12345678); }
                g_assert_cmphex(qtest_write_attrs(s, address, 4, attrs, 0xabcdef01),
                                ==, allow_write ? MEMTX_OK : MEMTX_ERROR);
                g_assert_cmphex(qtest_readl(s, address), ==,
                                allow_write ? 0xabcdef01 : 0x12345678);
                /* Neighboring unprotected words do not inherit this node APU. */
                g_assert_cmphex(qtest_write_attrs(s, address - 4, 4, attrs, tag), ==, MEMTX_OK);
                g_assert_cmphex(qtest_read_attrs(s, address + 16, 4, attrs, &value), ==, MEMTX_OK);
            }
        }
    }
    qtest_quit(s);
}

static void test_can_ram_apu_boundaries(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs denied = { .requester_id = 6 };
    for (unsigned module = 0; module < 5; module++) {
        uint64_t p = CAN_BASE(module) + 0x100, ram = CAN_RAM(module), value;
        can_enable(s, module);
        can_ram_apu_range(s, module, 0, 0x103, 0x203);
        qtest_writel(s, p, 1u << 28);
        qtest_writel(s, p + 8, 1u << 28);
        for (unsigned size = 1; size <= 4; size *= 2) {
            for (unsigned off = 0xfa; off < 0x20a; off++) {
                bool allowed = off + size <= 0x100 || off > 0x203;
                g_assert_cmphex(qtest_read_attrs(s, ram + off, size, denied, &value),
                                ==, allowed ? MEMTX_OK : MEMTX_ERROR);
                g_assert_cmphex(qtest_write_attrs(s, ram + off, size, denied, 0x12345678),
                                ==, allowed ? MEMTX_OK : MEMTX_ERROR);
            }
        }
        can_ram_apu_range(s, module, 0, 0x204, 0x200);
        g_assert_cmphex(qtest_write_attrs(s, ram + 0x100, 4, denied, 0xdeadbeef), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, ram + 0x100), ==, 0xdeadbeef);
        /* Zero start/end protects the first word, including its final byte. */
        can_ram_apu_range(s, module, 0, 0, 0);
        for (unsigned off = 0; off < 8; off++) {
            g_assert_cmphex(qtest_read_attrs(s, ram + off, 1, denied, &value),
                            ==, off < 4 ? MEMTX_ERROR : MEMTX_OK);
        }
    }
    qtest_quit(s);
}

static void test_can_ram_apu_vm_prs(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned module = 0; module < 5; module++) {
        can_enable(s, module);
        for (unsigned node = 0; node < 4; node++) {
            uint64_t p = CAN_BASE(module) + 0x100 + node * 0x400;
            uint64_t address = CAN_RAM(module) + 0x100 + node * 0x100, value;
            can_ram_apu_range(s, module, node, 0x100 + node * 0x100, 0x10c + node * 0x100);
            qtest_writel(s, p + 4, 0x80);
            qtest_writel(s, p + 12, 0x80);
            qtest_writel(s, p + 16, (1u << 19) | (1u << 2));
            qtest_writel(s, p + 20, (1u << 21) | (1u << 4));
            for (unsigned vm_valid = 0; vm_valid < 2; vm_valid++) {
                for (unsigned prs_valid = 0; prs_valid < 2; prs_valid++) {
                    for (unsigned vm = 0; vm < 8; vm++) {
                        for (unsigned prs = 0; prs < 8; prs++) {
                            MemTxAttrs attrs = { .requester_id = 39, .secure = true,
                                .pid = vm | (vm_valid << 3) | (prs << 4) | (prs_valid << 7) };
                            bool rd = (!vm_valid || vm == 2) && (!prs_valid || prs == 4);
                            bool wr = (!vm_valid || vm == 3) && (!prs_valid || prs == 5);
                            g_assert_cmphex(qtest_read_attrs(s, address, 4, attrs, &value),
                                            ==, rd ? MEMTX_OK : MEMTX_ERROR);
                            g_assert_cmphex(qtest_write_attrs(s, address, 4, attrs, 0x76543210),
                                            ==, wr ? MEMTX_OK : MEMTX_ERROR);
                        }
                    }
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_can_ram_apu_overlap(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs attrs = { .requester_id = 6 };
    uint64_t ram = CAN_RAM(0), b = CAN_BASE(0), value;
    can_enable(s, 0);
    for (unsigned n = 0; n < 2; n++) {
        can_ram_apu_range(s, 0, n, 0x100 + n * 0x100, 0x2fc + n * 0x100);
        qtest_writel(s, b + 0x100 + n * 0x400, 1u << 28);
        qtest_writel(s, b + 0x108 + n * 0x400, 1u << 28);
    }
    g_assert_cmphex(qtest_write_attrs(s, ram + 0x200, 4, attrs, 1), ==, MEMTX_ERROR);
    for (unsigned n = 0; n < 2; n++) {
        qtest_writel(s, b + 0x100 + n * 0x400, (1u << 28) | (1u << 6));
        qtest_writel(s, b + 0x108 + n * 0x400, (1u << 28) | (1u << 6));
    }
    g_assert_cmphex(qtest_write_attrs(s, ram + 0x200, 4, attrs, 0xcafef00d), ==, MEMTX_OK);
    g_assert_cmphex(qtest_read_attrs(s, ram + 0x200, 4, attrs, &value), ==, MEMTX_OK);
    g_assert_cmphex(value, ==, 0xcafef00d);
    /* P4 protects shared SFRs, not an unassigned message RAM range. */
    qtest_writel(s, b + 0x30, 0);
    qtest_writel(s, b + 0x38, 0);
    g_assert_cmphex(qtest_write_attrs(s, ram + 0x500, 4, attrs, 1), ==, MEMTX_OK);
    qtest_quit(s);
}

static void test_can_ram_apu_dma(void)
{
    QTestState *s = dma_power_test_init();
    uint32_t src = 0xb0408000, dst = 0xb0409000;
    for (unsigned module = 0; module < 5; module++) {
        uint64_t p = CAN_BASE(module) + 0x100;
        uint32_t ram = CAN_RAM(module) + 0x100;
        can_enable(s, module);
        can_ram_apu_range(s, module, 0, 0x100, 0x1fc);
        qtest_writel(s, p, 1u << 28);
        qtest_writel(s, p + 8, 1u << 28);
        qtest_writel(s, p + 12, 0); /* Default RDH permits TAG32..39. */
        for (unsigned unit = 0; unit < 2; unit++) {
            g_test_message("CAN%u DMA%u RAM access", module, unit);
            unsigned offset = unit ? 4 : 0;
            uint32_t bit = 1u << (unit ? 0 : 16); /* MODE.TAGOFF=0, TAG16/32. */
            qtest_writel(s, src, 0x12345678);
            qtest_writel(s, dst, 0);
            qtest_writel(s, ram, 0xdeadbeef);
            g_assert_cmphex(apu_dma_move(s, unit, 0, src, ram), ==, 1u << 17);
            g_assert_cmphex(qtest_readl(s, ram), ==, 0xdeadbeef);
            g_assert_cmphex(apu_dma_move(s, unit, 0, ram, dst), ==, 1u << 16);
            g_assert_cmphex(qtest_readl(s, dst), ==, 0);
            qtest_writel(s, p + offset, bit | (unit ? 0 : 1u << 28));
            qtest_writel(s, p + offset + 8, bit | (unit ? 0 : 1u << 28));
            g_assert_cmphex(apu_dma_move(s, unit, 0, src, ram), ==, 0);
            g_assert_cmphex(apu_dma_move(s, unit, 0, ram, dst), ==, 0);
            g_assert_cmphex(qtest_readl(s, dst), ==, 0x12345678);
        }
    }
    qtest_quit(s);
}

static void test_can_ram_apu_internal(void)
{
    QTestState *s = dma_power_test_init();
    uint64_t p = CAN_BASE(0) + 0x100, b = CAN_NODE(0, 0), ram = CAN_RAM(0);
    uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, received[8];
    can_enable(s, 0);
    can_configure(s, 0, 0, true);
    can_ram_apu_range(s, 0, 0, 0x100, 0x3ffc);
    qtest_writel(s, p, 1u << 28);
    qtest_writel(s, p + 8, 1u << 28);
    /* Only the debugger can access this region on the host bus. The CAN
     * engine must still read filters/TX and write RX and TX-event elements. */
    can_send(s, 0, 0x321u << 18, 8u << 16, data, sizeof(data));
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, b + 0xcc), ==, 0);
    g_assert_cmphex(qtest_readl(s, b + 0xd8), ==, 1);
    g_assert_cmphex(qtest_readl(s, b + 0xa4) & 127, ==, 1);
    qtest_memread(s, ram + 0x408, received, sizeof(received));
    g_assert_cmpmem(received, sizeof(received), data, sizeof(data));
    qtest_quit(s);
}

static void test_can_ram_apu_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_CAN_RAM_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_CAN_RAM_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-can-ram-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_CAN_RAM_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs denied = { .requester_id = 6 };
    for (unsigned module = 0; module < 5; module++) {
        uint64_t p = CAN_BASE(module) + 0x100;
        can_enable(from, module);
        qtest_writel(from, CAN_RAM(module) + 0x100, 0x12345670 + module);
        can_ram_apu_range(from, module, 0, 0x100, 0x10c);
        qtest_writel(from, p, 1u << 28);
        qtest_writel(from, p + 8, 1u << 28);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned module = 0; module < 5; module++) {
        uint64_t address = CAN_RAM(module) + 0x100, value;
        g_assert_cmphex(qtest_readl(to, address), ==, 0x12345670 + module);
        g_assert_cmphex(qtest_read_attrs(to, address, 4, denied, &value), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(to, address, 4, denied, 0), ==, MEMTX_ERROR);
    }
    qtest_system_reset(to);
    for (unsigned module = 0; module < 5; module++) {
        uint64_t address = CAN_RAM(module) + 0x100, value;
        g_assert_cmphex(qtest_read_attrs(to, address, 4, denied, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x12345670 + module);
        g_assert_cmphex(qtest_write_attrs(to, address, 4, denied, 0), ==, MEMTX_OK);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

/* The host window decomposes 64-bit transactions into 32-bit accesses. */
static void test_can_ram_apu_wide(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs attrs = { .requester_id = 6 };
    for (unsigned module = 0; module < 5; module++) {
        uint64_t p = CAN_BASE(module) + 0x100, ram = CAN_RAM(module), value;
        can_enable(s, module);
        can_ram_apu_range(s, module, 0, 0x200, 0x204);
        qtest_writel(s, p, (1u << 28) | (1u << 6));
        qtest_writel(s, p + 8, (1u << 28) | (1u << 6));
        g_assert_cmphex(qtest_write_attrs(s, ram + 0x200, 8, attrs,
                                         0x89abcdef12345678ULL), ==, MEMTX_OK);
        g_assert_cmphex(qtest_read_attrs(s, ram + 0x200, 8, attrs, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x89abcdef12345678ULL);
        for (unsigned half = 0; half < 2; half++) {
            /* Whole callbacks check permission before writing; separate
             * allowed 32-bit fragments can complete despite another error. */
            can_ram_apu_range(s, module, 0, 0x200 + half * 4, 0x200 + half * 4);
            qtest_writeq(s, ram + 0x200, 0x89abcdef12345678ULL);
            qtest_writel(s, p, 1u << 28);
            qtest_writel(s, p + 8, 1u << 28);
            g_assert_cmphex(qtest_write_attrs(s, ram + 0x200, 8, attrs,
                                             0xaabbccdd76543210ULL), ==, MEMTX_ERROR);
            g_assert_cmphex(qtest_readl(s, ram + 0x200), ==, half ? 0x76543210 : 0x12345678);
            g_assert_cmphex(qtest_readl(s, ram + 0x204), ==, half ? 0x89abcdef : 0xaabbccdd);
            g_assert_cmphex(qtest_read_attrs(s, ram + 0x200, 8, attrs, &value), ==, MEMTX_ERROR);
        }
    }
    qtest_quit(s);
}

#define LMU_CFG(n) (0xfb000000ULL + (n) * 0x10000)

static void test_lmu_protection(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned n = 0; n < 6; n++) {
        uint64_t b = LMU_CFG(n);
        qtest_writel(s, b + 0x300, 0x12345678);
        qtest_writel(s, b + 0x70, 12);
        qtest_writel(s, b + 0x300, 0xabcdef01);
        g_assert_cmphex(qtest_readl(s, b + 0x80), ==, 0x12345678);
        g_assert_cmphex(qtest_readl(s, b + 0x300), ==, 0x12345678);
        qtest_writel(s, b + 0x70, 0xf00); /* Locked SEL ignored. */
        g_assert_cmphex(qtest_readl(s, b + 0x70), ==, 4);
        qtest_writel(s, b + 0x70, 0xc600000b); /* Invalid Run -> CheckSec. */
        g_assert_cmphex(qtest_readl(s, b + 0x70), ==, 4);
        qtest_writel(s, b + 0x70, 9);
        g_assert_cmphex(qtest_readl(s, b + 0x70), ==, 1);
        qtest_writel(s, b + 0x28, 12);
        qtest_writel(s, b + 0x60, 0x300);
        g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 0);
        qtest_writel(s, b + 0x28, 9);
        qtest_writel(s, b + 0x60, 0x300);
        g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 0x200);
        qtest_writel(s, b + 0x60, 0);
        g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 0x200);
        qtest_writel(s, b + 0x60, 0x100);
        g_assert_cmphex(qtest_readl(s, b + 0x60), ==, 0);
    }
    qtest_quit(s);
}

static void test_lmu_access_width(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs attrs = { .requester_id = 0 }, user = { .user = true };
    for (unsigned n = 0; n < 6; n++) {
        uint64_t b = LMU_CFG(n), value;
        for (unsigned off = 0; off < 0x400; off += 4) {
            bool defined = off == 8 || off == 0x28 || off == 0x60 ||
                           off == 0x64 || off == 0x70 ||
                           (off >= 0x80 && off < 0x280) ||
                           (off >= 0x300 && off < 0x320);
            g_assert_cmphex(qtest_read_attrs(s, b + off, 4, attrs, &value),
                            ==, defined ? MEMTX_OK : MEMTX_DECODE_ERROR);
        }
        for (unsigned off = 0x28; off <= 0x318; off += 8) {
            g_assert_cmphex(qtest_read_attrs(s, b + off, 1, attrs, &value), ==, MEMTX_DECODE_ERROR);
            g_assert_cmphex(qtest_write_attrs(s, b + off, 2, attrs, 0), ==, MEMTX_DECODE_ERROR);
        }
        const unsigned word_only[] = { 8, 0x28, 0x60, 0x64, 0x70 };
        for (unsigned i = 0; i < G_N_ELEMENTS(word_only); i++) {
            g_assert_cmphex(qtest_read_attrs(s, b + word_only[i], 8, attrs, &value),
                            ==, MEMTX_DECODE_ERROR);
            g_assert_cmphex(qtest_write_attrs(s, b + word_only[i], 4, user, 0),
                            ==, MEMTX_ERROR);
        }
        g_assert_cmphex(qtest_write_attrs(s, b + 8, 4, attrs, 0), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x80, 8, attrs, 0), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x300, 8, user, 0), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x302, 4, attrs, 0), ==, MEMTX_DECODE_ERROR);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x300, 8, attrs,
                                        0x1122334455667788ULL), ==, MEMTX_OK);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x80, 8, user, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x1122334455667788ULL);
    }
    qtest_quit(s);
}

static void lmu_write_config(QTestState *s, uint64_t base, uint32_t seed)
{
    for (unsigned w = 0; w < 8; w++) {
        qtest_writel(s, base + 0x300 + w * 4, seed + w * 0x40);
    }
}

static void lmu_check_config(QTestState *s, uint64_t base, uint32_t seed)
{
    const uint32_t masks[] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
                              0x00ff00ff, 0x00ff00ff, 0xdfffffc0, 0xdfffffc0 };
    for (unsigned w = 0; w < 8; w++) {
        g_assert_cmphex(qtest_readl(s, base + w * 4), ==,
                        (seed + w * 0x40) & masks[w]);
    }
}

static void test_lmu_shadow(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned n = 0; n < 6; n++) {
        uint64_t b = LMU_CFG(n);
        for (unsigned region = 0; region < 16; region++) {
            qtest_writel(s, b + 0x70, region << 8);
            lmu_write_config(s, b, 0x11110000 + region * 0x100);
        }
        qtest_writel(s, b + 0x70, 12);
        for (unsigned region = 0; region < 16; region++) {
            qtest_writel(s, b + 0x70, (region << 8) | 9);
            g_assert_cmphex(qtest_readl(s, b + 0x70), ==, (region << 8) | 1);
            lmu_write_config(s, b, 0x22220000 + region * 0x100);
            lmu_check_config(s, b + 0x300, 0x22220000 + region * 0x100);
            lmu_check_config(s, b + 0x80 + region * 0x20, 0x11110000 + region * 0x100);
            qtest_writel(s, b + 0x70, (region << 8) | 12);
            lmu_check_config(s, b + 0x80 + region * 0x20, 0x22220000 + region * 0x100);
        }
    }
    qtest_quit(s);
}

static void test_lmu_owner(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned n = 0; n < 6; n++) {
        uint64_t b = LMU_CFG(n);
        /* TAG6, VM3 valid, PRS5 valid. */
        qtest_writel(s, b + 0x70, 0xc6db0000);
        for (unsigned tag = 0; tag < 40; tag++) {
            for (unsigned valid = 0; valid < 4; valid++) {
                MemTxAttrs attrs = { .requester_id = tag,
                    .pid = 0x53 | (valid & 1 ? 8 : 0) | (valid & 2 ? 0x80 : 0) };
                bool allowed = tag == 6 && valid == 3;
                uint32_t before = qtest_readl(s, b + 0x80);
                g_assert_cmphex(qtest_write_attrs(s, b + 0x300, 4, attrs,
                    0x12340000 + tag * 4 + valid), ==, MEMTX_OK);
                g_assert_cmphex(qtest_readl(s, b + 0x80), ==,
                    allowed ? 0x12340000 + tag * 4 + valid : before);
            }
        }
        MemTxAttrs owner = { .requester_id = 6, .pid = 0xdb };
        g_assert_cmphex(qtest_write_attrs(s, b + 0x70, 4, owner, 0x80000000), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, b + 0x70), ==, 0);
        qtest_writel(s, b + 0x70, 14);
        qtest_writel(s, b + 0x70, 9);
        g_assert_cmphex(qtest_readl(s, b + 0x70), ==, 6);
    }
    qtest_quit(s);
}

static void test_lmu_secure_shadow(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs secure = { .requester_id = 12, .secure = true };
    for (unsigned n = 0; n < 6; n++) {
        uint64_t b = LMU_CFG(n);
        qtest_writel(s, b + 0x70, 0x500);
        lmu_write_config(s, b, 0x11110000);
        qtest_writel(s, b + 0x70, 0xdc00050d); /* Owner Cerberus, RunSec. */
        qtest_writel(s, b + 0x70, 0x50a);
        lmu_write_config(s, b, 0x22220000);
        qtest_writel(s, b + 0x70, 0x50b);
        lmu_check_config(s, b + 0x120, 0x11110000);
        lmu_check_config(s, b + 0x300, 0x22220000);
        qtest_writel(s, b + 0x300, 0xabcdef01);
        lmu_check_config(s, b + 0x300, 0x22220000);
        qtest_writel(s, b + 0x70, 0x50d); /* Owner cannot approve secure check. */
        g_assert_cmphex(qtest_readl(s, b + 0x70) & 7, ==, 3);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x70, 4, secure, 0x90d), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, b + 0x70) & 0xf07, ==, 0x505);
        lmu_check_config(s, b + 0x120, 0x22220000);
    }
    qtest_quit(s);
}

static void test_lmu_apu_alarm(void)
{
    for (unsigned n = 0; n < 6; n++) {
        QTestState *s = dma_power_test_init();
        uint64_t b = LMU_CFG(n);
        unsigned bit = 1 + (n % 4) * 7;
        for (unsigned unit = 0; unit < 2; unit++) {
            qtest_writel(s, SMU_SAFE(unit) + 0x1c, 0xbc);
            qtest_writel(s, SMU_SAFE(unit) + 0x18,
                         qtest_readl(s, SMU_SAFE(unit) + 0x18) | 3);
            qtest_writel(s, SMU_SAFE(unit) + 0x1c, 0);
            qtest_writel(s, SMU_SAFE(unit), 0);
        }
        qtest_writel(s, b + 0x70, 12);
        qtest_writel(s, b + 0x300, 0);
        for (unsigned unit = 0; unit < 2; unit++) {
            g_assert_cmphex(qtest_readl(s, SMU_GROUP(unit, 7) + 0x18), ==, 1u << bit);
        }
        qtest_quit(s);
    }
}

static void test_lmu_config_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_LMU_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_LMU_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-lmu-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_LMU_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    for (unsigned n = 0; n < 6; n++) {
        uint64_t b = LMU_CFG(n);
        qtest_writel(from, b + 0x70, 0x600);
        lmu_write_config(from, b, 0x11110000 + n * 0x100);
        qtest_writel(from, b + 0x70, 0x60c);
        qtest_writel(from, b + 0x70, 0x609);
        if (!legacy) { lmu_write_config(from, b, 0x22220000 + n * 0x100); }
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned n = 0; n < 6; n++) {
        uint64_t b = LMU_CFG(n);
        lmu_check_config(to, b + 0x140, 0x11110000 + n * 0x100);
        lmu_check_config(to, b + 0x300, (legacy ? 0x11110000 : 0x22220000) + n * 0x100);
        qtest_writel(to, b + 0x70, 0x60c);
        lmu_check_config(to, b + 0x140, (legacy ? 0x11110000 : 0x22220000) + n * 0x100);
    }
    qtest_system_reset(to);
    for (unsigned n = 0; n < 6; n++) {
        g_assert_cmphex(qtest_readl(to, LMU_CFG(n) + 0x80), ==, 0x10000003);
        g_assert_cmphex(qtest_readl(to, LMU_CFG(n) + 0x64), ==, 0x400);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

static GArray *peripheral_prots(void)
{
    GArray *a = g_array_new(false, false, sizeof(uint64_t));
    uint64_t address;
    for (unsigned i = 0; i < 6; i++) {
        address = LMU_CFG(i) + 0x28; g_array_append_val(a, address);
        address = LMU_CFG(i) + 0x70; g_array_append_val(a, address);
    }
    for (unsigned i = 0; i < 5; i++) {
        address = CAN_BASE(i) + 0x18; g_array_append_val(a, address);
        address = CAN_BASE(i) + 0x1c; g_array_append_val(a, address);
    }
    for (unsigned i = 0; i < 8; i++) {
        address = 0xf4401020ULL + i * 0x200; g_array_append_val(a, address);
        address += 4; g_array_append_val(a, address);
    }
    for (unsigned i = 0; i < 3; i++) {
        address = 0xf44d0020ULL + i * 0x20000; g_array_append_val(a, address);
        address += 4; g_array_append_val(a, address);
    }
    const unsigned ports[] = { 0, 1, 2, 3, 4, 10, 13, 14, 15, 16, 20,
                              21, 22, 23, 25, 30, 31, 32, 33, 34, 35, 40 };
    for (unsigned i = 0; i < G_N_ELEMENTS(ports); i++) {
        address = 0xf003a030ULL + ports[i] * 0x400; g_array_append_val(a, address);
        for (unsigned g = 0; g < 8; g++) {
            address = 0xf003a0acULL + ports[i] * 0x400 + g * 0x20;
            g_array_append_val(a, address);
        }
    }
    const uint64_t single[] = { 0xf0064020, 0xf0064024, 0xf006000c,
                               0xf0060010, 0xf4410024, 0xf4414024 };
    g_array_append_vals(a, single, G_N_ELEMENTS(single));
    g_assert_cmpuint(a->len, ==, 248);
    return a;
}

static void test_peripheral_protinit_basic(void)
{
    QTestState *s = dma_power_test_init();
    GArray *a = peripheral_prots();
    for (unsigned i = 0; i < a->len; i++) {
        uint64_t reg = g_array_index(a, uint64_t, i);
        g_assert_cmphex(qtest_readl(s, reg) & 7, ==, 0);
        qtest_writel(s, reg, 0xdc000000); /* Define owner, remain Init. */
        g_assert_cmphex(qtest_readl(s, reg), ==, 0x5c000000);
    }
    qtest_writel(s, 0xf0060154, 0x10000);
    g_assert_cmphex(qtest_readl(s, 0xf0060154), ==, 0x10000);
    for (unsigned i = 0; i < a->len; i++) {
        g_assert_cmphex(qtest_readl(s, g_array_index(a, uint64_t, i)), ==, 0x5c000006);
    }
    /* Cyber-security controls remain in their independently controlled domain. */
    const uint64_t cs[] = { 0xf0060014, 0xf0060058, 0xf0064028,
                           0xf4410028, 0xf4414028 };
    for (unsigned i = 0; i < G_N_ELEMENTS(cs); i++) {
        g_assert_cmphex(qtest_readl(s, cs[i]), ==, 0x4c000000);
    }
    g_assert_cmphex(qtest_write_attrs(s, 0xf0060154, 4,
        MEMTXATTRS_UNSPECIFIED, 0), ==, MEMTX_ERROR); /* SMM PROTE also locked. */
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0xf0060154), ==, 0);
    for (unsigned i = 0; i < a->len; i++) {
        g_assert_cmphex(qtest_readl(s, g_array_index(a, uint64_t, i)), ==, 0);
    }
    g_array_unref(a);
    qtest_quit(s);
}

static void test_peripheral_protinit_states(void)
{
    QTestState *s = dma_power_test_init();
    GArray *a = peripheral_prots();
    for (unsigned i = 0; i < a->len; i++) {
        uint64_t reg = g_array_index(a, uint64_t, i);
        unsigned state = reg == 0xf006000c ? 1 : i % 7;
        if (state == 1) {
            qtest_writel(s, reg, 12); qtest_writel(s, reg, 9);
        } else if (state == 2 || state == 3) {
            qtest_writel(s, reg, 13); qtest_writel(s, reg, 10);
            if (state == 3) { qtest_writel(s, reg, 11); }
        } else if (state) {
            qtest_writel(s, reg, state | 8);
        }
        g_assert_cmphex(qtest_readl(s, reg) & 7, ==, state);
    }
    qtest_writeb(s, 0xf0060156, 1); /* Partial write setting PINIT_DONE. */
    qtest_writel(s, 0xf0060154, 0);
    g_assert_cmphex(qtest_readl(s, 0xf0060154), ==, 0x10000);
    for (unsigned i = 0; i < a->len; i++) {
        uint64_t reg = g_array_index(a, uint64_t, i);
        unsigned state = reg == 0xf006000c ? 1 : i % 7;
        g_assert_cmphex(qtest_readl(s, reg) & 7, ==, state ? state : 6);
    }
    g_array_unref(a);
    qtest_quit(s);
}

static void test_peripheral_protinit_shadow(void)
{
    QTestState *s = dma_power_test_init();
    qtest_writel(s, LMU_CFG(0) + 0x70, 12);
    qtest_writel(s, LMU_CFG(0) + 0x70, 9);
    lmu_write_config(s, LMU_CFG(0), 0x12340000);
    qtest_writel(s, 0xf0060154, 0x10000);
    g_assert_cmphex(qtest_readl(s, LMU_CFG(0) + 0x70), ==, 1);
    g_assert_cmphex(qtest_readl(s, LMU_CFG(0) + 0x80), ==, 0x10000003);
    lmu_check_config(s, LMU_CFG(0) + 0x300, 0x12340000);
    qtest_writel(s, LMU_CFG(0) + 0x70, 12);
    lmu_check_config(s, LMU_CFG(0) + 0x80, 0x12340000);
    qtest_quit(s);
}

static void test_peripheral_protinit_reset(void)
{
    QTestState *s = dma_power_test_init();
    GArray *a = peripheral_prots();
    for (unsigned app = 0; app < 2; app++) {
        /* The application retains permission to request a software reset. */
        qtest_writel(s, 0xf006000c, 12); qtest_writel(s, 0xf006000c, 9);
        qtest_writel(s, 0xf0060154, 0x10000);
        g_assert_cmphex(qtest_readl(s, LMU_CFG(5) + 0x70), ==, 6);
        dma_debug_reset_request(s, app);
        g_assert_cmphex(qtest_readl(s, 0xf0060154), ==, 0);
        for (unsigned i = 0; i < a->len; i++) {
            g_assert_cmphex(qtest_readl(s, g_array_index(a, uint64_t, i)), ==, 0);
        }
    }
    g_array_unref(a);
    qtest_quit(s);
}

static void test_peripheral_protinit_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_PROTINIT_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_PROTINIT_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-protinit-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_PROTINIT_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    GArray *a = peripheral_prots();
    qtest_writel(from, 0xf006000c, 12); qtest_writel(from, 0xf006000c, 9);
    qtest_writel(from, 0xf0060154, 0x10000);
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    qtest_writel(to, 0xf0060154, 0); /* No new rising edge. */
    for (unsigned i = 0; i < a->len; i++) {
        uint64_t reg = g_array_index(a, uint64_t, i);
        g_assert_cmphex(qtest_readl(to, reg) & 7, ==,
                        reg == 0xf006000c ? 1 : legacy ? 0 : 6);
    }
    qtest_system_reset(to);
    qtest_writel(to, 0xf0060154, 0x10000);
    for (unsigned i = 0; i < a->len; i++) {
        g_assert_cmphex(qtest_readl(to, g_array_index(a, uint64_t, i)) & 7, ==, 6);
    }
    g_array_unref(a);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

/* TC4Dx UM 4.5, 4.6.1.169: trusted debug inputs, native OCS and timing. */
static void stm_debug_pin(QTestState *s, unsigned core, unsigned pin, bool level)
{
    g_autofree char *path = g_strdup_printf("/machine/soc/tc4x-cpu%u/stm", core);
    qtest_set_irq_in(s, path, "debug", pin, level);
}

static void stm_debug_pause(QTestState *s, unsigned core, unsigned mode)
{
    stm_debug_pin(s, core, 0, true);
    qtest_writel(s, CPU_BASE(core) + 4, (1u << 28) | (mode << 24));
    stm_debug_pin(s, core, 1, true);
}

static void test_stm_ocds_disabled(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned core = 0; core < 6; core++) {
        qtest_writel(s, CPU_BASE(core) + 4, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 4), ==, 0);
    }
    /* SMM OEN alone is not CPU DBGSR.DE && DBGCFG.EN. */
    dma_debug_reset_oen(s, true);
    qtest_writel(s, CPU_BASE(0) + 4, 0x11000000);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(0) + 4), ==, 0);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readq(s, CPU_BASE(0) + 0x20), ==, 50);
    qtest_quit(s);
}

static void test_stm_ocds_modes(void)
{
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(2);
    stm_debug_pin(s, 2, 0, true);
    stm_debug_pin(s, 2, 1, true);
    for (unsigned mode = 0; mode <= 2; mode++) {
        qtest_writeq(s, b + 0x20, 100);
        qtest_writel(s, b + 4, 0x10000000 | (mode << 24));
        g_assert_cmphex(qtest_readl(s, b + 4), ==,
                        (mode << 24) | (mode ? 1u << 29 : 0));
        qtest_writel(s, b + 4, 0xe000ffff); /* SUS_P=0, no field changes. */
        qtest_clock_step(s, 200);
        g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, mode ? 100 : 110);
        g_assert_cmpuint(qtest_readq(s, b + 0x138), ==, mode ? 100 : 110);
    }
    qtest_writel(s, b + 4, 0x10000000);
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0);
    qtest_clock_step(s, 20);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 101);
    qtest_quit(s);
}

static void test_stm_ocds_enable_gate(void)
{
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(1);
    qtest_clock_step(s, 37);
    stm_debug_pause(s, 1, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 1);
    stm_debug_pin(s, 1, 0, false);
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x01000000);
    qtest_writel(s, b + 4, 0x12000000); /* Debug off: ignored, configuration retained. */
    qtest_clock_step(s, 2);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 1);
    qtest_clock_step(s, 1);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 2);
    stm_debug_pin(s, 1, 0, true);
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x21000000);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 2);
    stm_debug_pin(s, 1, 1, false);
    qtest_clock_step(s, 20);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 3);
    qtest_quit(s);
}

static void test_stm_ocds_six_cores(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned core = 0; core < 6; core++) {
        qtest_writeq(s, CPU_BASE(core) + 0x20, 100 + core);
        if (core & 1) {
            stm_debug_pause(s, core, 2);
        }
    }
    qtest_clock_step(s, 1000);
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmpuint(qtest_readq(s, CPU_BASE(core) + 0x20), ==,
                         100 + core + ((core & 1) ? 0 : 50));
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 4), ==,
                        (core & 1) ? 0x22000000 : 0);
    }
    qtest_quit(s);
}

static void test_stm_ocds_counter_write(void)
{
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(4);
    qtest_clock_step(s, 17);
    stm_debug_pause(s, 4, 1);
    qtest_writeq(s, b + 0x138, UINT64_MAX - 1);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, UINT64_MAX - 1);
    stm_debug_pin(s, 4, 1, false);
    qtest_clock_step(s, 19); /* Writing the counter starts a new full period. */
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, UINT64_MAX - 1);
    qtest_clock_step(s, 21);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 0);
    qtest_quit(s);
}

static void test_stm_ocds_compare(void)
{
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(3);
    const uint64_t src = 0xf4432000 + (8 + 3 * 16 + 2) * 4;
    qtest_writel(s, b + 0x128, 0x001f001f);
    qtest_writel(s, b + 0x120, 5);
    qtest_writel(s, b + 0x124, 100);
    qtest_writel(s, b + 0x130, 5);
    qtest_writel(s, b + 0x12c, 1);
    qtest_writel(s, src, (1u << 23) | 61);
    qtest_clock_step(s, 37);
    stm_debug_pause(s, 3, 2);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, b + 0x134), ==, 0);
    g_assert_cmphex(qtest_readl(s, src) & (1u << 24), ==, 0);
    qtest_writel(s, b + 0x120, 6); /* Registers are writable while suspended. */
    g_assert_cmpuint(qtest_readl(s, b + 0x120), ==, 6);
    stm_debug_pin(s, 3, 1, false);
    qtest_clock_step(s, 82);
    g_assert_cmphex(qtest_readl(s, b + 0x134), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, b + 0x134), ==, 1);
    g_assert_cmphex(qtest_readl(s, src) & (1u << 24), ==, 1u << 24);
    stm_debug_pause(s, 3, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, b + 0x134), ==, 1); /* Sticky status survives. */
    qtest_quit(s);
}

static void test_stm_ocds_clc_phase(void)
{
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(0);
    qtest_clock_step(s, 17);
    qtest_writel(s, b, 1);
    qtest_clock_step(s, 1000);
    qtest_writel(s, b, 0);
    qtest_clock_step(s, 2);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 1);
    qtest_quit(s);
}

static void test_stm_ocds_clock_gating(void)
{
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(0), ccu = 0xf0064410;
    uint32_t cfg = qtest_readl(s, ccu);
    qtest_clock_step(s, 37);
    stm_debug_pause(s, 0, 1);
    qtest_writel(s, b, 1);
    qtest_writel(s, b + 4, 0x10000000); /* CLC disabled blocks OCS writes. */
    stm_debug_pin(s, 0, 1, false);
    qtest_clock_step(s, 1000);
    qtest_writel(s, b, 0);
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x01000000);
    qtest_clock_step(s, 3);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 2);
    qtest_writel(s, ccu, cfg & ~0x1f000000u);
    stm_debug_pause(s, 0, 2);
    qtest_clock_step(s, 1000);
    qtest_writel(s, ccu, cfg);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 2);
    stm_debug_pin(s, 0, 1, false);
    qtest_clock_step(s, 20);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 3);
    qtest_quit(s);
}

static void test_stm_ocds_reset(gconstpointer opaque)
{
    unsigned mode = GPOINTER_TO_UINT(opaque);
    bool app = mode & 1, keep = mode & 2;
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(0);
    dma_debug_reset_oen(s, keep);
    qtest_clock_step(s, 37);
    for (unsigned core = 0; core < 6; core++) {
        stm_debug_pause(s, core, 1);
    }
    qtest_clock_step(s, 1000);
    dma_debug_reset_request(s, app);
    for (unsigned core = 0; core < 6; core++) {
        g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 4), ==, keep ? 0x21000000 : 0);
        g_assert_cmpuint(qtest_readq(s, CPU_BASE(core) + 0x20), ==, app ? 1 : 0);
    }
    if (keep) {
        qtest_clock_step(s, 1000);
        g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, app ? 1 : 0);
        stm_debug_pin(s, 0, 1, false);
    }
    qtest_clock_step(s, app ? 3 : 20);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, app ? 2 : 1);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 0);
    qtest_quit(s);
}

static void test_stm_ocds_kernel_reset(void)
{
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(3);
    qtest_clock_step(s, 37);
    stm_debug_pause(s, 3, 1);
    qtest_set_irq_in(s, "/machine/soc/tc4x-cpu3", "kernel-reset", 0, 1);
    wait_kernel_reset(s, 3, 2);
    g_assert_cmphex(qtest_readl(s, b + 4), ==, 0x21000000);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 1);
    stm_debug_pin(s, 3, 1, false);
    qtest_clock_step(s, 3);
    g_assert_cmpuint(qtest_readq(s, b + 0x20), ==, 2);
    qtest_quit(s);
}

static void test_stm_ocds_reset_source(void)
{
    QTestState *s = dma_power_test_init();
    const uint64_t b = CPU_BASE(5), qspi = 0xf4401000;
    qtest_writel(s, qspi, 0);
    qtest_writel(s, qspi + 0xc, 0x100);
    qtest_writel(s, qspi + 0x148, 0x12345678);
    qtest_writel(s, b + 0x128, 0x001f001f);
    qtest_writel(s, b + 0x120, 5);
    qtest_writel(s, b + 0x124, 1000);
    qtest_writel(s, 0xf0060118, 3u << 15);
    qtest_clock_step(s, 37);
    stm_debug_pause(s, 5, 1);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, qspi + 0x14), ==, 0);
    stm_debug_pin(s, 5, 1, false);
    qtest_clock_step(s, 62);
    g_assert_cmphex(qtest_readl(s, qspi + 0x14), ==, 0);
    qtest_clock_step(s, 1);
    qtest_clock_step(s, 79);
    g_assert_cmphex(qtest_readl(s, qspi + 0x14), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, qspi + 0x14), ==, 0x101);
    g_assert_cmphex(qtest_readl(s, qspi + 0x148), ==, 0);
    qtest_quit(s);
}

static void test_stm_ocds_migration(gconstpointer opaque)
{
    unsigned mode = GPOINTER_TO_UINT(opaque);
    bool legacy = mode >= 3, clc = mode == 2 || mode == 4, paused = mode == 1;
    const char *old = legacy && clc ?
        "QTEST_QEMU_BINARY_STM_OCDS_CLC_OLD" :
        "QTEST_QEMU_BINARY_STM_OCDS_OLD";
    if (legacy && !g_getenv(old)) {
        g_test_skip(legacy && clc ?
            "QTEST_QEMU_BINARY_STM_OCDS_CLC_OLD is required" :
            "QTEST_QEMU_BINARY_STM_OCDS_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-stm-debug-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? old : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    const uint64_t b = CPU_BASE(4);
    qtest_writel(from, b + 0x128, 0x001f001f);
    qtest_writel(from, b + 0x120, 5);
    qtest_writel(from, b + 0x124, 1000);
    qtest_writel(from, b + 0x130, 5);
    int64_t now = qtest_clock_step(from, 37);
    if (!legacy) {
        stm_debug_pin(from, 4, 0, true);
        qtest_writel(from, b + 4, 0x11000000);
    }
    if (paused) {
        stm_debug_pin(from, 4, 1, true);
    }
    if (clc) {
        qtest_writel(from, b, 1);
    }
    qtest_clock_set(to, now);
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    if (paused || clc) {
        qtest_clock_step(to, 1000);
        g_assert_cmphex(qtest_readl(to, b + 0x134), ==, 0);
        if (clc) {
            qtest_writel(to, b, 0);
        }
        if (paused) {
            g_assert_cmphex(qtest_readl(to, b + 4), ==, 0x21000000);
            stm_debug_pin(to, 4, 1, false);
        }
    }
    g_assert_cmphex(qtest_readl(to, b + 4), ==, legacy ? 0 : 0x01000000);
    /* Old CLC snapshots already lost 17 ns; preserve their saved behavior. */
    qtest_clock_step(to, legacy && clc ? 79 : 62);
    g_assert_cmphex(qtest_readl(to, b + 0x134), ==, 0);
    qtest_clock_step(to, 1);
    g_assert_cmphex(qtest_readl(to, b + 0x134), ==, 1);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

/* LMU SRAM: actual master transactions, aliases, overlap and old RAM streams. */
#define LMU_RAM(n) (0x90400000ULL + (n) * 0x80000)
#define LMU_DEBUG (1ULL << 28)

static void lmu_sram_region(QTestState *s, unsigned bank, unsigned region,
                             uint32_t lower, uint32_t upper,
                             uint64_t reads, uint64_t writes)
{
    uint64_t b = LMU_CFG(bank);
    uint32_t words[] = { writes, writes >> 32, reads, reads >> 32,
                        0x00ff00ff, 0x00ff00ff, lower, upper };
    qtest_writel(s, b + 0x70, region << 8);
    for (unsigned w = 0; w < 8; w++) {
        qtest_writel(s, b + 0x300 + w * 4, words[w]);
    }
}

static void lmu_sram_clear_regions(QTestState *s, unsigned bank)
{
    for (unsigned r = 0; r < 16; r++) {
        lmu_sram_region(s, bank, r, 0, 0, 0, 0);
    }
}

static void test_lmu_sram_basic(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 0 };
    uint64_t value;
    for (unsigned bank = 0; bank < 6; bank++) {
        uint64_t b = LMU_RAM(bank);
        qtest_writel(s, b + 64, 0x12345678);
        lmu_sram_clear_regions(s, bank);
        lmu_sram_region(s, bank, 0, b, b + 0x80000, LMU_DEBUG, LMU_DEBUG);
        /* Write denial is silent on the bus; old contents must survive. */
        g_assert_cmphex(qtest_write_attrs(s, b + 64, 4, cpu, 0xaabbccdd), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, b + 64), ==, 0x12345678);
        g_assert_cmphex(qtest_read_attrs(s, b + 64, 4, cpu, &value), ==, MEMTX_ERROR);
        lmu_sram_region(s, bank, 0, b, b + 0x80000, LMU_DEBUG | 1, LMU_DEBUG | 1);
        g_assert_cmphex(qtest_write_attrs(s, b + 64, 4, cpu, 0xaabbccdd), ==, MEMTX_OK);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x20000040, 4, cpu, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0xaabbccdd);
    }
    qtest_quit(s);
}

static void test_lmu_sram_tags(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned bank = 0; bank < 6; bank++) {
        uint32_t b = LMU_RAM(bank);
        qtest_writel(s, b, 0x12345678);
        lmu_sram_clear_regions(s, bank);
        for (unsigned tag = 0; tag < 64; tag++) {
            uint64_t value;
            MemTxAttrs yes = { .requester_id = tag };
            MemTxAttrs no = { .requester_id = (tag + 1) % 64 };
            lmu_sram_region(s, bank, 0, b, b + 64, 1ULL << tag, 1ULL << tag);
            g_assert_cmphex(qtest_read_attrs(s, b, 4, yes, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0x12345678);
            g_assert_cmphex(qtest_read_attrs(s, b, 4, no, &value), ==, MEMTX_ERROR);
            g_assert_cmphex(qtest_write_attrs(s, b, 4, no, 0x76543210), ==, MEMTX_OK);
            g_assert_cmphex(qtest_read_attrs(s, b, 4, yes, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0x12345678);
        }
    }
    qtest_quit(s);
}

static void test_lmu_sram_overlap(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 1 };
    uint64_t value;
    lmu_sram_clear_regions(s, 0);
    /* Read and write grants may be provided by different overlapping regions. */
    lmu_sram_region(s, 0, 0, 0x90400000, 0x90400080, 2, 0);
    lmu_sram_region(s, 0, 15, 0x90400000, 0x90400080, 0, 2);
    lmu_sram_region(s, 0, 7, 0x90400000, 0x90400080, 0, 0);
    g_assert_cmphex(qtest_write_attrs(s, 0xb040007c, 4, cpu, 0xabcdef01), ==, MEMTX_OK);
    g_assert_cmphex(qtest_read_attrs(s, 0x9040007c, 4, cpu, &value), ==, MEMTX_OK);
    g_assert_cmphex(value, ==, 0xabcdef01);
    g_assert_cmphex(qtest_read_attrs(s, 0x90400080, 4, cpu, &value), ==, MEMTX_ERROR);
    qtest_quit(s);
}

static void test_lmu_sram_width(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 0 };
    lmu_sram_clear_regions(s, 0);
    lmu_sram_region(s, 0, 0, 0x90400040, 0x90400080, LMU_DEBUG | 1, LMU_DEBUG | 1);
    for (unsigned size = 1; size <= 8; size *= 2) {
        uint64_t value, mask = UINT64_MAX >> (64 - size * 8);
        uint32_t addr = 0x90400080 - size;
        g_assert_cmphex(qtest_write_attrs(s, addr, size, cpu, 0x123456789abcdef0ULL), ==, MEMTX_OK);
        g_assert_cmphex(qtest_read_attrs(s, addr + 0x20000000, size, cpu, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x123456789abcdef0ULL & mask);
        g_assert_cmphex(qtest_read_attrs(s, 0x90400080, size, cpu, &value), ==, MEMTX_ERROR);
        g_assert_cmphex(qtest_read_attrs(s, 0x90400040 - size, size, cpu, &value), ==, MEMTX_ERROR);
    }
    /* Unconfirmed extra 2 MiB retains storage compatibility, no invented APU. */
    qtest_writel(s, 0xb0700000, 0xcafe1234);
    qtest_writel(s, 0x908ffffc, 0x98765432);
    g_assert_cmphex(qtest_readl(s, 0x90700000), ==, 0xcafe1234);
    g_assert_cmphex(qtest_readl(s, 0xb08ffffc), ==, 0x98765432);
    qtest_quit(s);
}

static void test_lmu_sram_attributes(void)
{
    QTestState *s = dma_power_test_init();
    lmu_sram_clear_regions(s, 0);
    lmu_sram_region(s, 0, 0, 0x90400000, 0x90400040, UINT64_MAX, UINT64_MAX);
    qtest_writel(s, LMU_CFG(0) + 0x310, 0x00020004); /* VM write 1, read 2. */
    qtest_writel(s, LMU_CFG(0) + 0x314, 0x00400080); /* PRS write 6, read 7. */
    for (unsigned pid = 0; pid < 256; pid++) {
        MemTxAttrs attrs = { .requester_id = 48, .pid = pid };
        bool read = (!(pid & 8) || (pid & 7) == 2) &&
                    (!(pid & 128) || ((pid >> 4) & 7) == 7);
        bool write = (!(pid & 8) || (pid & 7) == 1) &&
                     (!(pid & 128) || ((pid >> 4) & 7) == 6);
        uint64_t value;
        qtest_writel(s, 0x90400000, 0x12345678); /* Debugger has no VM/PRS-valid. */
        g_assert_cmphex(qtest_write_attrs(s, 0x90400000, 4, attrs, 0x87654321), ==, MEMTX_OK);
        g_assert_cmphex(qtest_readl(s, 0x90400000), ==, write ? 0x87654321 : 0x12345678);
        g_assert_cmphex(qtest_read_attrs(s, 0xb0400000, 4, attrs, &value), ==,
                        read ? MEMTX_OK : MEMTX_ERROR);
    }
    qtest_quit(s);
}

static void test_lmu_sram_debug(void)
{
    QTestState *s = dma_power_test_init();
    uint64_t value;
    MemTxAttrs debug = { .debug = true };
    qtest_writel(s, 0xb0400000, 0x12345678);
    lmu_sram_clear_regions(s, 0);
    lmu_sram_region(s, 0, 0, 0x90400000, 0x90400040, 1, 1);
    g_assert_cmphex(qtest_read_attrs(s, 0x90400000, 4, debug, &value), ==, MEMTX_ERROR);
    for (unsigned cpu = 0; cpu < 6; cpu++) {
        g_autofree char *select = qtest_hmp(s, "cpu %u", cpu);
        g_autofree char *deny = qtest_hmp(s, "x /1wx 0xb0400000");
        g_assert_null(strstr(deny, "12345678"));
        lmu_sram_region(s, 0, 0, 0x90400000, 0x90400040, 1 | LMU_DEBUG, 1 | LMU_DEBUG);
        g_autofree char *allow = qtest_hmp(s, "x /1wx 0x90400000");
        g_assert_nonnull(strstr(allow, "12345678"));
        qtest_writel(s, 0x70000000 - cpu * 0x10000000 + 0x100, 0x76543210);
        g_autofree char *local = qtest_hmp(s, "x /1wx 0xd0000100");
        g_assert_nonnull(strstr(local, "76543210"));
        lmu_sram_region(s, 0, 0, 0x90400000, 0x90400040, 1, 1);
    }
    qtest_quit(s);
}

static void test_lmu_sram_vmt(void)
{
    QTestState *s = dma_power_test_init();
    static const unsigned instances[] = { 0, 0, 1, 1, 3, 3 };
    static const unsigned shells[] = { 19, 20, 12, 13, 12, 13 };
    for (unsigned bank = 0; bank < 6; bank++) {
        uint32_t ram = LMU_RAM(bank);
        uint64_t base = 0xf0400000ULL + instances[bank] * 0x20000;
        uint64_t mc = base + 0x1000 + shells[bank] * 0x200;
        uint32_t bit = 1u << shells[bank];
        qtest_writel(s, ram, 0x12345678);
        qtest_writel(s, ram + 0x7fffc, 0xabcdef01);
        lmu_sram_clear_regions(s, bank); /* All SRI masters denied. */
        qtest_writel(s, base, 0);
        qtest_writel(s, base + 0x80, bit);
        qtest_writel(s, mc + 0xc, 0x8001);
        qtest_clock_step(s, 1000000);
        g_assert_cmphex(qtest_readl(s, mc + 0x10), ==, 1);
        g_assert_true(qtest_readl(s, base + 0x8c) & bit);
        lmu_sram_region(s, bank, 0, ram, ram + 0x80000, LMU_DEBUG, LMU_DEBUG);
        g_assert_cmphex(qtest_readl(s, ram), ==, 0);
        g_assert_cmphex(qtest_readl(s, ram + 0x7fffc), ==, 0);
    }
    qtest_quit(s);
}

static void test_lmu_sram_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_LMU_SRAM_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_LMU_SRAM_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-lmu-sram-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_LMU_SRAM_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    for (unsigned bank = 0; bank < 10; bank++) {
        qtest_writel(from, LMU_RAM(bank), 0x12345670 | bank);
        qtest_writel(from, LMU_RAM(bank) + 0x7fffc, 0xabcdef00 | bank);
        if (bank < 6) {
            lmu_sram_clear_regions(from, bank);
            lmu_sram_region(from, bank, 0, LMU_RAM(bank), LMU_RAM(bank) + 0x80000,
                             LMU_DEBUG, LMU_DEBUG);
        }
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned bank = 0; bank < 10; bank++) {
        uint64_t value;
        MemTxAttrs cpu = { .requester_id = 0 };
        g_assert_cmphex(qtest_readl(to, LMU_RAM(bank)), ==, 0x12345670 | bank);
        g_assert_cmphex(qtest_readl(to, LMU_RAM(bank) + 0x2007fffc), ==, 0xabcdef00 | bank);
        if (bank < 6) {
            g_assert_cmphex(qtest_read_attrs(to, LMU_RAM(bank), 4, cpu, &value), ==, MEMTX_ERROR);
        }
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

static void test_lmu_sram_geth(gconstpointer opaque)
{
    unsigned denied = GPOINTER_TO_INT(opaque);
    /* TAG48 transmits; TAG49 receives. Restrict each ring and buffer separately. */
    QTestState *s = dma_power_test_init();
    uint8_t packet[64], received[64];
    geth_test_packet(packet);
    geth_test_config(s, true, 1);
    qtest_memwrite(s, GETH_TX_BUFFER, packet, sizeof(packet));
    geth_test_desc(s, GETH_TX_RING, GETH_TX_BUFFER, 0, 0x80000040, 0xb0000040);
    geth_test_desc(s, GETH_RX_RING, GETH_RX_BUFFER, 0, 0, 0xc0000000);
    lmu_sram_clear_regions(s, 0);
    const uint32_t buffers[] = { GETH_TX_RING, GETH_TX_BUFFER, GETH_RX_RING, GETH_RX_BUFFER };
    for (unsigned r = 0; r < 4; r++) {
        uint64_t tag = 1ULL << (r < 2 ? 48 : 49);
        uint64_t rd = LMU_DEBUG | ((denied == r + 1) ? 0 : tag);
        uint64_t wr = LMU_DEBUG | ((denied == r + 5) ? 0 : tag);
        lmu_sram_region(s, 0, r, buffers[r], buffers[r] + 64, rd, wr);
    }
    qtest_writel(s, GETH_CH(0) + 0x24, GETH_TX_RING + 16);
    qtest_clock_step(s, 10000);
    if (denied == 1 || denied == 2) {
        g_assert_true(qtest_readl(s, GETH_CH(0) + 0x60) & 0x1000);
        g_assert_true(qtest_readl(s, GETH_TX_RING + 12) & 0x80000000);
    } else if (denied == 3) {
        g_assert_true(qtest_readl(s, GETH_CH(1) + 0x60) & 0x1000);
    } else {
        qtest_memread(s, GETH_RX_BUFFER, received, sizeof(received));
        if (denied == 8) {
            uint8_t zero[64] = { 0 };
            g_assert_cmpmem(received, sizeof(received), zero, sizeof(zero));
        } else {
            g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
        }
        g_assert_false(qtest_readl(s, GETH_CH(0) + 0x60) & 0x1000);
        g_assert_false(qtest_readl(s, GETH_CH(1) + 0x60) & 0x1000);
        g_assert_cmphex(qtest_readl(s, GETH_TX_RING + 12) & 0x80000000, ==,
                        denied == 5 ? 0x80000000 : 0);
        g_assert_cmphex(qtest_readl(s, GETH_RX_RING + 12) & 0x80000000, ==,
                        denied == 7 ? 0x80000000 : 0);
    }
    qtest_quit(s);
}

static void test_lmu_sram_dma(gconstpointer opaque)
{
    unsigned denied = GPOINTER_TO_INT(opaque);
    for (unsigned unit = 0; unit < 2; unit++) {
        QTestState *s = dma_power_test_init();
        uint64_t base = 0xf4410000ULL + unit * 0x4000;
        uint64_t tag = 1ULL << (unit ? 32 : 16);
        qtest_writel(s, base, 0);
        qtest_writel(s, 0xb0400100, 0x12345678);
        dma_test_config(s, base, 0, 1 | (2u << 21), 0x08000088);
        for (unsigned bank = 0; bank < 2; bank++) {
            lmu_sram_clear_regions(s, bank);
            lmu_sram_region(s, bank, 0, LMU_RAM(bank), LMU_RAM(bank) + 0x80000,
                LMU_DEBUG | (denied == 1 && bank == 0 ? 0 : tag),
                LMU_DEBUG | (denied == 2 && bank == 1 ? 0 : tag));
        }
        qtest_writel(s, base + 0x201c, 1u << 31);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, denied ? 0 : 0x12345678);
        g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, denied == 1 ? 0x10000 : 0);
        qtest_quit(s);
    }
}

/* CPU SPR/DLMU configuration: independent per-core, per-region contracts. */
#define CPU_MEM_PROT(c, k) (CPU_BASE(c) + 0xe008 + (k) * 0x40)
#define CPU_MEM_CFG(c, k) (CPU_BASE(c) + 0xe020 + (k) * 0x40)
#define CPU_MEM_ACTIVE(c, k, r) (CPU_BASE(c) + 0xe200 + (k) * 0x200 + (r) * 0x20)

static void cpu_mem_pattern(QTestState *s, uint64_t address, uint32_t seed,
                            unsigned kind, bool write)
{
    const uint32_t masks[] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
                              0x00ff00ff, 0x00ff00ff,
                              kind ? 0xdfffffc0 : 0xffffffc0,
                              kind ? 0xdfffffc0 : 0xffffffc0 };
    for (unsigned w = 0; w < 8; w++) {
        if (write) {
            qtest_writel(s, address + w * 4, seed + w * 0x40);
        } else {
            g_assert_cmphex(qtest_readl(s, address + w * 4), ==,
                            (seed + w * 0x40) & masks[w]);
        }
    }
}

static void cpu_mem_defaults(QTestState *s)
{
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            const uint32_t reset[] = { 0x10000003, 0, UINT32_MAX, UINT32_MAX,
                                      0x00ff00ff, 0x00ff00ff, 0,
                                      k ? 0xdfffffc0 : 0xffffffc0 };
            g_assert_cmphex(qtest_readl(s, CPU_MEM_PROT(c, k)), ==, 0);
            for (unsigned r = 0; r < 17; r++) {
                uint64_t base = r == 16 ? CPU_MEM_CFG(c, k) : CPU_MEM_ACTIVE(c, k, r);
                for (unsigned w = 0; w < 8; w++) {
                    g_assert_cmphex(qtest_readl(s, base + w * 4), ==, reset[w]);
                }
            }
        }
    }
}

static void test_cpu_memory_config_reset(void)
{
    QTestState *s = dma_power_test_init();
    cpu_mem_defaults(s);
    for (unsigned app = 0; app < 2; app++) {
        for (unsigned c = 0; c < 6; c++) {
            for (unsigned k = 0; k < 2; k++) {
                qtest_writel(s, CPU_MEM_PROT(c, k), 0xf00);
                cpu_mem_pattern(s, CPU_MEM_CFG(c, k), 0xaabbccff, k, true);
                qtest_writel(s, CPU_MEM_PROT(c, k), 0xf0e);
            }
        }
        dma_debug_reset_request(s, app);
        cpu_mem_defaults(s);
    }
    qtest_quit(s);
}

static void test_cpu_memory_config_regions(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            uint64_t p = CPU_MEM_PROT(c, k), cfg = CPU_MEM_CFG(c, k);
            for (unsigned r = 0; r < 16; r++) {
                qtest_writel(s, p, r << 8);
                cpu_mem_pattern(s, cfg, 0xe11100ff + c * 0x1000 + r * 0x200, k, true);
            }
            for (unsigned r = 0; r < 16; r++) {
                qtest_writel(s, p, r << 8);
                uint32_t seed = 0xe11100ff + c * 0x1000 + r * 0x200;
                cpu_mem_pattern(s, cfg, seed, k, false);
                cpu_mem_pattern(s, CPU_MEM_ACTIVE(c, k, r), seed, k, false);
                qtest_writel(s, CPU_MEM_ACTIVE(c, k, r), 0);
                cpu_mem_pattern(s, CPU_MEM_ACTIVE(c, k, r), seed, k, false);
            }
        }
    }
    qtest_quit(s);
}

static void test_cpu_memory_config_shadow(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            uint64_t p = CPU_MEM_PROT(c, k), cfg = CPU_MEM_CFG(c, k);
            qtest_writel(s, p, 0xf00);
            cpu_mem_pattern(s, cfg, 0x111100ff, k, true);
            qtest_writel(s, p, 12);
            /* Selecting another region must not seed the shadow from it. */
            for (unsigned r = 0; r < 16; r++) {
                qtest_writel(s, p, (r << 8) | 9);
                cpu_mem_pattern(s, cfg, r ? 0x222200ff + (r - 1) * 0x200 : 0x111100ff, k, false);
                cpu_mem_pattern(s, cfg, 0x222200ff + r * 0x200, k, true);
                g_assert_cmphex(qtest_readl(s, CPU_MEM_ACTIVE(c, k, r)), ==,
                                r == 15 ? 0x111100ff : 0x10000003);
                qtest_writel(s, p, (r << 8) | 12);
                cpu_mem_pattern(s, CPU_MEM_ACTIVE(c, k, r), 0x222200ff + r * 0x200, k, false);
                /* Locked SEL is preserved when no unlock is requested. */
                qtest_writel(s, p, ((r ^ 15) << 8));
                g_assert_cmphex(qtest_readl(s, p), ==, (r << 8) | 4);
            }
        }
    }
    qtest_quit(s);
}

static void test_cpu_memory_config_secure(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs secure = { .requester_id = 12, .secure = true };
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            uint64_t p = CPU_MEM_PROT(c, k), cfg = CPU_MEM_CFG(c, k);
            qtest_writel(s, p, 0x500);
            cpu_mem_pattern(s, cfg, 0x11110000, k, true);
            qtest_writel(s, p, 0xdc00050d);
            qtest_writel(s, p, 0x50a);
            cpu_mem_pattern(s, cfg, 0x22220000, k, true);
            qtest_writel(s, p, 0x50b);
            cpu_mem_pattern(s, CPU_MEM_ACTIVE(c, k, 5), 0x11110000, k, false);
            g_assert_cmphex(qtest_write_attrs(s, p, 4, MEMTXATTRS_UNSPECIFIED, 0x50d), ==, MEMTX_ERROR);
            g_assert_cmphex(qtest_write_attrs(s, cfg, 4, secure, 0), ==, MEMTX_ERROR);
            g_assert_cmphex(qtest_write_attrs(s, p, 4, secure, 0x90d), ==, MEMTX_OK);
            g_assert_cmphex(qtest_readl(s, p), ==, 0x5c000505);
            cpu_mem_pattern(s, CPU_MEM_ACTIVE(c, k, 5), 0x22220000, k, false);
            /* Switching between locked states keeps the selected target. */
            g_assert_cmphex(qtest_write_attrs(s, p, 4, secure, 0x70c), ==, MEMTX_OK);
            g_assert_cmphex(qtest_write_attrs(s, p, 4, secure, 0x709), ==, MEMTX_ERROR);
            /* Run -> Config is owner-only; secure is not automatically owner. */
            qtest_writel(s, p, 0x709);
            g_assert_cmphex(qtest_readl(s, p), ==, 0x5c000701);
        }
    }
    qtest_quit(s);
}

static void test_cpu_memory_config_kernel(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            qtest_writel(s, CPU_MEM_PROT(c, k), 0xd00);
            cpu_mem_pattern(s, CPU_MEM_CFG(c, k), 0x111100ff, k, true);
            qtest_writel(s, CPU_MEM_PROT(c, k), 0xd0c);
            qtest_writel(s, CPU_MEM_PROT(c, k), 0xd09);
            cpu_mem_pattern(s, CPU_MEM_CFG(c, k), 0x222200ff, k, true);
        }
        qtest_writel(s, CPU_BASE(c) + 0xd000, 1);
        qtest_writel(s, CPU_BASE(c) + 0xd004, 1);
        wait_kernel_reset(s, c, 4);
        for (unsigned k = 0; k < 2; k++) {
            g_assert_cmphex(qtest_readl(s, CPU_MEM_PROT(c, k)), ==, 0xd01);
            cpu_mem_pattern(s, CPU_MEM_ACTIVE(c, k, 13), 0x111100ff, k, false);
            cpu_mem_pattern(s, CPU_MEM_CFG(c, k), 0x222200ff, k, false);
            qtest_writel(s, CPU_MEM_PROT(c, k), 0xd0c);
            cpu_mem_pattern(s, CPU_MEM_ACTIVE(c, k, 13), 0x222200ff, k, false);
        }
    }
    qtest_quit(s);
}

static void test_cpu_memory_config_owner(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            uint64_t p = CPU_MEM_PROT(c, k), cfg = CPU_MEM_CFG(c, k);
            qtest_writel(s, p, 0xc6db0000);
            for (unsigned tag = 0; tag < 64; tag++) {
                for (unsigned valid = 0; valid < 4; valid++) {
                    MemTxAttrs attrs = { .requester_id = tag,
                        .pid = 0x53 | (valid & 1 ? 8 : 0) | (valid & 2 ? 0x80 : 0) };
                    bool allowed = tag == 6 && valid == 3;
                    uint32_t before = qtest_readl(s, CPU_MEM_ACTIVE(c, k, 0));
                    uint32_t value = 0x12340000 + tag * 4 + valid;
                    g_assert_cmphex(qtest_write_attrs(s, cfg, 4, attrs, value), ==,
                                    allowed ? MEMTX_OK : MEMTX_ERROR);
                    g_assert_cmphex(qtest_readl(s, CPU_MEM_ACTIVE(c, k, 0)), ==,
                                    allowed ? value : before);
                }
            }
            MemTxAttrs owner = { .requester_id = 6, .pid = 0xdb };
            /* Owner change and SEL are evaluated atomically using old owner. */
            g_assert_cmphex(qtest_write_attrs(s, p, 4, owner, 0xdc000e00), ==, MEMTX_OK);
            g_assert_cmphex(qtest_readl(s, p), ==, 0x5c000e00);
            qtest_writel(s, cfg, 0x98765432);
            g_assert_cmphex(qtest_readl(s, CPU_MEM_ACTIVE(c, k, 14)), ==, 0x98765432);
        }
    }
    qtest_quit(s);
}

static void test_cpu_memory_config_width(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs user = { .requester_id = 0, .user = true };
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            uint64_t addresses[] = { CPU_MEM_PROT(c, k), CPU_MEM_CFG(c, k),
                                     CPU_MEM_ACTIVE(c, k, 0) };
            for (unsigned i = 0; i < G_N_ELEMENTS(addresses); i++) {
                uint64_t b = addresses[i], value;
                uint32_t original = qtest_readl(s, b);
                g_assert_cmphex(qtest_read_attrs(s, b, 4, user, &value), ==, MEMTX_OK);
                g_assert_cmphex(qtest_write_attrs(s, b, 4, user, 0), ==, MEMTX_ERROR);
                for (unsigned width = 1; width <= 8; width *= 2) {
                    if (width == 4) { continue; }
                    g_assert_cmphex(qtest_read_attrs(s, b, width, user, &value), !=, MEMTX_OK);
                    g_assert_cmphex(qtest_write_attrs(s, b, width, MEMTXATTRS_UNSPECIFIED, UINT64_MAX), !=, MEMTX_OK);
                    g_assert_cmphex(qtest_readl(s, b), ==, original);
                }
                for (unsigned lane = 1; lane < 4; lane++) {
                    g_assert_cmphex(qtest_write_attrs(s, b + lane, 4, MEMTXATTRS_UNSPECIFIED, UINT32_MAX), !=, MEMTX_OK);
                    g_assert_cmphex(qtest_readl(s, b), ==, original);
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_cpu_memory_config_initdone(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            uint64_t p = CPU_MEM_PROT(c, k);
            qtest_writel(s, p, (c << 8));
            if (k) {
                qtest_writel(s, p, (c << 8) | 12);
                qtest_writel(s, p, (c << 8) | 9);
            }
        }
    }
    qtest_writel(s, 0xf0060154, 0x10000);
    for (unsigned c = 0; c < 6; c++) {
        g_assert_cmphex(qtest_readl(s, CPU_MEM_PROT(c, 0)), ==, (c << 8) | 6);
        g_assert_cmphex(qtest_readl(s, CPU_MEM_PROT(c, 1)), ==, (c << 8) | 1);
        g_assert_cmphex(qtest_write_attrs(s, CPU_MEM_CFG(c, 0), 4, MEMTXATTRS_UNSPECIFIED, 0), ==, MEMTX_ERROR);
        qtest_writel(s, CPU_MEM_CFG(c, 1), 0x12345678);
        g_assert_cmphex(qtest_readl(s, CPU_MEM_ACTIVE(c, 1, c)), ==, 0x10000003);
    }
    qtest_quit(s);
}

static void test_cpu_memory_config_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    const char *old = "QTEST_QEMU_BINARY_CPU_MEMORY_CONFIG_OLD";
    if (legacy && !g_getenv(old)) {
        g_test_skip("QTEST_QEMU_BINARY_CPU_MEMORY_CONFIG_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-cpu-memory-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? old : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    for (unsigned c = 0; c < 6; c++) {
        for (unsigned k = 0; k < 2; k++) {
            qtest_writel(to, CPU_MEM_CFG(c, k), 0xdeadbeef);
            if (!legacy) {
                qtest_writel(from, CPU_MEM_PROT(c, k), 0x600);
                cpu_mem_pattern(from, CPU_MEM_CFG(c, k), 0x111100ff, k, true);
                qtest_writel(from, CPU_MEM_PROT(c, k), 0x60c);
                qtest_writel(from, CPU_MEM_PROT(c, k), 0x609);
                cpu_mem_pattern(from, CPU_MEM_CFG(c, k), 0x222200ff, k, true);
            }
        }
    }
    /* Existing Init must not be replay-locked during migration. */
    if (legacy) { qtest_writel(from, 0xf0060154, 0x10000); }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to,
        "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from,
        "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    if (legacy) {
        cpu_mem_defaults(to);
    } else {
        for (unsigned c = 0; c < 6; c++) {
            for (unsigned k = 0; k < 2; k++) {
                g_assert_cmphex(qtest_readl(to, CPU_MEM_PROT(c, k)), ==, 0x601);
                cpu_mem_pattern(to, CPU_MEM_ACTIVE(c, k, 6), 0x111100ff, k, false);
                cpu_mem_pattern(to, CPU_MEM_CFG(c, k), 0x222200ff, k, false);
                qtest_writel(to, CPU_MEM_PROT(c, k), 0x60c);
                cpu_mem_pattern(to, CPU_MEM_ACTIVE(c, k, 6), 0x222200ff, k, false);
            }
        }
    }
    qtest_system_reset(to);
    cpu_mem_defaults(to);
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

static void cpu_integrity_expect(QTestState *s, unsigned core,
                                 uint32_t address, uint32_t status)
{
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19210), ==, address);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19214), ==, status);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19024), ==, 0);
}

static void test_cpu_integrity_first_latch(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };

    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        uint64_t value;

        g_assert_cmphex(qtest_write_attrs(s, b + 0x1fe28, 4, master, 0x12345678), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, b + 0x1fe28, 0x3201);
        /* A later error and software writes cannot replace the first record. */
        qtest_writel(s, b + 0x19210, 0xaabbccdd);
        qtest_writel(s, b + 0x19214, UINT32_MAX);
        qtest_writel(s, b + 0xe0a8, 1u << 28);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x1fe1c, 4, master, &value), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, b + 0x1fe28, 0x3201);
        qtest_writel(s, b + 0x19214, 0);
        cpu_integrity_expect(s, c, b + 0x1fe28, 0x3200);
        master.requester_id = 17;
        g_assert_cmphex(qtest_read_attrs(s, b + 0x1fe1c, 4, master, &value), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, b + 0x1fe1c, 0x3221);
        master.requester_id = 16;
        qtest_writel(s, b + 0xe0a8, UINT32_MAX);
    }
    qtest_quit(s);
}

static void test_cpu_integrity_master_attributes(void)
{
    QTestState *s = dma_power_test_init();
    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        for (unsigned tag = 0; tag < 64; tag++) {
            uint64_t grant = 1ULL << ((tag + 1) & 63);
            MemTxAttrs clear = { .requester_id = (tag + 1) & 63 };
            qtest_writel(s, b + 0xe0a0, grant);
            qtest_writel(s, b + 0xe0a4, grant >> 32);
            for (unsigned valid = 0; valid < 4; valid++) {
                MemTxAttrs deny = { .requester_id = tag, .pid = 0x53 |
                    (valid & 1 ? 8 : 0) | (valid & 2 ? 0x80 : 0) };
                uint32_t info = 0x3001 | (tag << 5) |
                    (valid & 1 ? 0x0b000000 : 0) | (valid & 2 ? 0x00d00000 : 0);
                g_assert_cmphex(qtest_write_attrs(s, b + 0x19214, 4, clear, 0), ==, MEMTX_OK);
                g_assert_cmphex(qtest_write_attrs(s, b + 0x1fe28, 4, deny, 0x12345678), ==, MEMTX_ERROR);
                cpu_integrity_expect(s, c, b + 0x1fe28, info);
            }
        }
        qtest_writel(s, b + 0xe0a0, 0x10000003);
        qtest_writel(s, b + 0xe0a4, 0);
    }
    qtest_quit(s);
}

static void test_cpu_integrity_prot_targets(void)
{
    QTestState *s = dma_power_test_init();
    const unsigned prot[] = { 0xe008, 0xe048, 0xe080, 0xe088, 0xe0c0, 0xe0d8 };
    MemTxAttrs master = { .requester_id = 32, .pid = 0x91 };

    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        for (unsigned i = 0; i < G_N_ELEMENTS(prot); i++) {
            qtest_writel(s, b + 0x19214, 0);
            g_assert_cmphex(qtest_write_attrs(s, b + prot[i], 4, master, 9), ==, MEMTX_ERROR);
            g_assert_cmphex(qtest_readl(s, b + prot[i]), ==, 0);
            cpu_integrity_expect(s, c, b + prot[i], 0x00903401);
        }
    }
    qtest_quit(s);
}

static void test_cpu_integrity_kernel_clear(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x1fe28, 4, master, 0x12345678), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, b + 0x1fe28, 0x3201);
        qtest_writel(s, b + 0xd000, 1);
        qtest_writel(s, b + 0xd004, 1);
        wait_kernel_reset(s, c, 4);
        cpu_integrity_expect(s, c, 0, 0);
    }
    qtest_quit(s);
}


static void test_cpu_integrity_qualification(void)
{
    QTestState *s = dma_power_test_init();
    const unsigned regs[] = { 0x19020, 0x19024, 0x19210, 0x19214 };
    MemTxAttrs user = { .requester_id = 0, .user = true };
    MemTxAttrs debug = { .requester_id = 28 };

    qtest_writel(s, SMU_SAFE(0), 0);
    qtest_writel(s, SMU_SAFE(1), 0);
    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        uint64_t value;
        for (unsigned i = 0; i < G_N_ELEMENTS(regs); i++) {
            for (unsigned width = 1; width <= 2; width++) {
                g_assert_cmphex(qtest_read_attrs(s, b + regs[i], width, debug, &value), !=, MEMTX_OK);
                g_assert_cmphex(qtest_write_attrs(s, b + regs[i], width, debug, UINT32_MAX), !=, MEMTX_OK);
            }
            g_assert_cmphex(qtest_write_attrs(s, b + regs[i], 4, user, UINT32_MAX), ==, MEMTX_ERROR);
            g_assert_cmphex(qtest_read_attrs(s, b + regs[i], 4, user, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0);
            qtest_writel(s, b + regs[i], UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, b + regs[i]), ==, 0);
        }
        g_assert_cmphex(qtest_read_attrs(s, b + 0x19210, 8, debug, &value), !=, MEMTX_OK);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x19210, 8, debug, UINT64_MAX), !=, MEMTX_OK);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x19020, 8, debug, &value), !=, MEMTX_OK);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x19020, 8, debug, UINT64_MAX), !=, MEMTX_OK);
        cpu_integrity_expect(s, c, 0, 0);
        for (unsigned u = 0; u < 2; u++) {
            g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, c) + 0x18) & 2, ==, 0);
        }
        /* An APU denial of the record itself still records the offending address. */
        qtest_writel(s, b + 0xe0a8, 1u << 28);
        g_assert_cmphex(qtest_read_attrs(s, b + 0x19210, 4, user, &value), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, b + 0x19210, 0x3001);
        /* A denied attempt to clear cannot acknowledge the first record. */
        user.user = false;
        user.requester_id = 16;
        g_assert_cmphex(qtest_write_attrs(s, b + 0x19214, 4, user, 0), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, b + 0x19210, 0x3001);
        user.user = true;
        user.requester_id = 0;
    }
    qtest_quit(s);
}

static void test_cpu_integrity_stm(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16, .pid = 0x91 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        for (unsigned stm = 0; stm < 2; stm++) {
            uint32_t target = b + (stm ? 0x120 : 0x4);
            uint32_t cfg = b + (stm ? 0xe0e0 : 0xe0a0);
            qtest_writel(s, b + 0x19214, 0);
            g_assert_cmphex(qtest_write_attrs(s, target, 4, master, 0x1234), ==, MEMTX_ERROR);
            cpu_integrity_expect(s, c, target, 0x00903201);
            qtest_writel(s, cfg + 8, 1u << 28);
            qtest_writel(s, b + 0x19214, 0);
            g_assert_cmphex(qtest_read_attrs(s, target, 4, master, &value), ==, MEMTX_ERROR);
            cpu_integrity_expect(s, c, target, 0x00903201);
            qtest_writel(s, cfg + 8, UINT32_MAX);
        }
        /* SFR PROTE rejects even a granted master after the protection locks. */
        qtest_writel(s, b + 0xe0a0, 0x10010003);
        qtest_writel(s, b + 0xe080, 0x0e);
        qtest_writel(s, b + 0x19214, 0);
        g_assert_cmphex(qtest_write_attrs(s, b, 4, master, 1), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, b, 0x00903201);
    }
    qtest_quit(s);
}

static void cpu_integrity_smu_clear(QTestState *s, unsigned core)
{
    for (unsigned u = 0; u < 2; u++) {
        qtest_writel(s, SMU_SAFE(u), 5);
        qtest_writel(s, SMU_GROUP(u, core) + 0x18, 2);
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, core) + 0x18) & 2, ==, 0);
    }
}

static void test_cpu_integrity_smu(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    /* START filters this alarm, but the CPU still captures the violation. */
    g_assert_cmphex(qtest_write_attrs(s, CPU_BASE(0) + 0x1fe28, 4, master, 0), ==, MEMTX_ERROR);
    cpu_integrity_expect(s, 0, CPU_BASE(0) + 0x1fe28, 0x3201);
    for (unsigned u = 0; u < 2; u++) {
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, 0) + 0x18) & 2, ==, 0);
        qtest_writel(s, SMU_SAFE(u), 0);
    }
    qtest_writel(s, CPU_BASE(0) + 0x19214, 0);
    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        g_assert_cmphex(qtest_write_attrs(s, b + 0x1fe28, 4, master, 0), ==, MEMTX_ERROR);
        for (unsigned u = 0; u < 2; u++) {
            for (unsigned g = 0; g < 6; g++) {
                g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, g) + 0x18) & 2, ==, g == c ? 2 : 0);
            }
        }
        cpu_integrity_smu_clear(s, c);
        /* A second violation reasserts the alarm even while PIETR is frozen. */
        g_assert_cmphex(qtest_write_attrs(s, b + 0x1fe24, 4, master, 0), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, b + 0x1fe28, 0x3201);
        qtest_writel(s, b + 0x19214, 0);
        for (unsigned u = 0; u < 2; u++) {
            g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, c) + 0x18) & 2, ==, 2);
        }
        cpu_integrity_smu_clear(s, c);
        qtest_clock_step(s, 1000);
        for (unsigned u = 0; u < 2; u++) {
            g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, c) + 0x18) & 2, ==, 0);
        }
    }
    qtest_quit(s);
}

static void test_cpu_integrity_system_reset(gconstpointer opaque)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    for (unsigned c = 0; c < 6; c++) {
        g_assert_cmphex(qtest_write_attrs(s, CPU_BASE(c) + 0x1fe28, 4, master, 0), ==, MEMTX_ERROR);
        cpu_integrity_expect(s, c, CPU_BASE(c) + 0x1fe28, 0x3201);
    }
    dma_debug_reset_request(s, GPOINTER_TO_INT(opaque));
    for (unsigned c = 0; c < 6; c++) {
        cpu_integrity_expect(s, c, 0, 0);
    }
    qtest_quit(s);
}

static void test_cpu_integrity_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_CPU_INTEGRITY_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_CPU_INTEGRITY_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-cpu-integrity-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_CPU_INTEGRITY_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs master = { .requester_id = 32, .pid = 0xb9 };
    for (unsigned u = 0; u < 2; u++) {
        qtest_writel(from, SMU_SAFE(u), 0);
        qtest_writel(to, SMU_SAFE(u), 0);
    }
    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        /* Destination stale records must not leak into an old stream. */
        g_assert_cmphex(qtest_write_attrs(to, b + 0x1fe28, 4, master, 0), ==, MEMTX_ERROR);
        if (!legacy) {
            g_assert_cmphex(qtest_write_attrs(from, b + 0x1fe24, 4, master, 0), ==, MEMTX_ERROR);
            if (c & 1) {
                qtest_writel(from, b + 0x19214, 0);
            }
            /* Restore must not synthesize a new alarm from an existing record. */
            cpu_integrity_smu_clear(from, c);
        }
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = CPU_BASE(c);
        cpu_integrity_expect(to, c, legacy ? 0 : b + 0x1fe24,
                             legacy ? 0 : 0x09b03401 - (c & 1));
        for (unsigned u = 0; u < 2; u++) {
            g_assert_cmphex(qtest_readl(to, SMU_GROUP(u, c) + 0x18) & 2, ==, 0);
        }
        qtest_writel(to, b + 0x19214, 0);
        g_assert_cmphex(qtest_write_attrs(to, b + 0x1fe28, 4, master, 0), ==, MEMTX_ERROR);
        cpu_integrity_expect(to, c, b + 0x1fe28, 0x09b03401);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

/* Native DLMU reads: target CPU records, aliases and master attributes. */
#define DLMU_RAM(c) (0x90000000ULL + (c) * 0x80000)

static void dlmu_read_region(QTestState *s, unsigned core, unsigned region,
                             uint32_t lower, uint32_t upper, uint64_t reads)
{
    uint32_t words[] = { 1u << 28, 0, reads, reads >> 32,
                        0x00ff00ff, 0x00ff00ff, lower, upper };
    qtest_writel(s, CPU_MEM_PROT(core, 1), region << 8);
    for (unsigned w = 0; w < 8; w++) {
        qtest_writel(s, CPU_MEM_CFG(core, 1) + w * 4, words[w]);
    }
}

static void dlmu_read_clear(QTestState *s, unsigned core)
{
    for (unsigned r = 0; r < 16; r++) {
        dlmu_read_region(s, core, r, 0, 0, 0);
    }
}

static void dlmu_read_expect(QTestState *s, unsigned core,
                             uint32_t address, uint32_t status)
{
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19020), ==, address);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19024), ==, status);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19210), ==, 0);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19214), ==, 0);
}

static void test_dlmu_read_basic(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 0 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = DLMU_RAM(c) + 64;

        qtest_writel(s, address, 0x12345678 + c);
        dlmu_read_clear(s, c);
        dlmu_read_region(s, c, 0, DLMU_RAM(c), DLMU_RAM(c) + 0x80000, LMU_DEBUG);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, cpu, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(s, c, address, 0x3001);
        g_assert_cmphex(qtest_readl(s, address), ==, 0x12345678 + c);
        qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
        g_assert_cmphex(qtest_read_attrs(s, address + 0x20000000, 4, cpu, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(s, c, address + 0x20000000, 0x3001);
        dlmu_read_region(s, c, 15, DLMU_RAM(c), DLMU_RAM(c) + 0x80000, 1);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, cpu, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x12345678 + c);
        g_assert_cmphex(qtest_read_attrs(s, address + 0x20000000, 4, cpu, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x12345678 + c);
    }
    qtest_quit(s);
}

static void test_dlmu_read_tags(void)
{
    QTestState *s = dma_power_test_init();

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = DLMU_RAM(c);

        qtest_writel(s, address, 0x98765432);
        dlmu_read_clear(s, c);
        for (unsigned tag = 0; tag < 64; tag++) {
            MemTxAttrs yes = { .requester_id = tag };
            MemTxAttrs no = { .requester_id = (tag + 1) & 63 };
            uint64_t value;

            dlmu_read_region(s, c, 7, address, address + 64, 1ULL << tag);
            qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
            g_assert_cmphex(qtest_read_attrs(s, address + 0x20000000, 4, yes, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0x98765432);
            g_assert_cmphex(qtest_read_attrs(s, address + 0x20000000, 4, no, &value), ==, MEMTX_ERROR);
            dlmu_read_expect(s, c, address + 0x20000000, 0x3001 | (((tag + 1) & 63) << 5));
        }
    }
    qtest_quit(s);
}

static void test_dlmu_read_attributes(void)
{
    QTestState *s = dma_power_test_init();
    uint32_t address = DLMU_RAM(5) + 0x100;

    qtest_writel(s, address, 0x12345678);
    dlmu_read_clear(s, 5);
    dlmu_read_region(s, 5, 3, address, address + 64, UINT64_MAX);
    qtest_writel(s, CPU_MEM_CFG(5, 1) + 16, 0x00ff0004); /* read VM2 */
    qtest_writel(s, CPU_MEM_CFG(5, 1) + 20, 0x00ff0080); /* read PRS7 */
    for (unsigned pid = 0; pid < 256; pid++) {
        MemTxAttrs attrs = { .requester_id = 49, .pid = pid };
        bool allowed = (!(pid & 8) || (pid & 7) == 2) &&
                       (!(pid & 128) || ((pid >> 4) & 7) == 7);
        uint64_t value;
        uint32_t info = 0x3621 | ((pid & 8) ? ((pid & 15) << 24) : 0) |
                               ((pid & 128) ? ((pid & 240) << 16) : 0);

        qtest_writel(s, CPU_BASE(5) + 0x19024, 0);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, attrs, &value), ==,
                        allowed ? MEMTX_OK : MEMTX_ERROR);
        if (allowed) {
            g_assert_cmphex(value, ==, 0x12345678);
            g_assert_cmphex(qtest_readl(s, CPU_BASE(5) + 0x19024) & 1, ==, 0);
        } else {
            dlmu_read_expect(s, 5, address, info);
        }
    }
    qtest_quit(s);
}

static void test_dlmu_read_first_latch(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16, .pid = 0xeb };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = DLMU_RAM(c);

        dlmu_read_clear(s, c);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, master, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(s, c, address, 0x0be03201);
        qtest_writel(s, CPU_BASE(c) + 0x19020, 0x12345678);
        qtest_writel(s, CPU_BASE(c) + 0x19024, UINT32_MAX);
        g_assert_cmphex(qtest_read_attrs(s, address + 0x20000040, 4, master, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(s, c, address, 0x0be03201);
        qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
        dlmu_read_expect(s, c, address, 0x0be03200);
        g_assert_cmphex(qtest_read_attrs(s, address + 0x20000040, 4, master, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(s, c, address + 0x20000040, 0x0be03201);
    }
    qtest_quit(s);
}

static void test_dlmu_read_bounds(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 0 };

    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = DLMU_RAM(c);
        uint64_t value;

        dlmu_read_clear(s, c);
        dlmu_read_region(s, c, 15, b + 64, b + 128, 1);
        dlmu_read_region(s, c, 7, b + 64, b + 128, 0);
        for (unsigned size = 1; size <= 8; size *= 2) {
            uint64_t mask = UINT64_MAX >> (64 - size * 8);
            uint32_t addr = b + 128 - size;

            g_assert_cmphex(qtest_write_attrs(s, addr, size,
                (MemTxAttrs) { .requester_id = 28 }, 0x123456789abcdef0ULL), ==, MEMTX_OK);
            g_assert_cmphex(qtest_read_attrs(s, addr + 0x20000000, size, cpu, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0x123456789abcdef0ULL & mask);
            qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
            g_assert_cmphex(qtest_read_attrs(s, b + 128, size, cpu, &value), ==, MEMTX_ERROR);
            dlmu_read_expect(s, c, b + 128, 0x3001);
            qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
            g_assert_cmphex(qtest_read_attrs(s, b + 0x20000040 - size, size, cpu, &value), ==, MEMTX_ERROR);
            dlmu_read_expect(s, c, b + 0x20000040 - size, 0x3001);
        }
        /* An inverted region must not wrap into an allow-all grant. */
        dlmu_read_region(s, c, 15, b + 128, b + 64, 1);
        g_assert_cmphex(qtest_read_attrs(s, b + 64, 4, cpu, &value), ==, MEMTX_ERROR);
    }
    qtest_quit(s);
}

static void test_dlmu_read_shadow(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 0 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = DLMU_RAM(c);

        qtest_writel(s, b, 0x76543210);
        dlmu_read_clear(s, c);
        dlmu_read_region(s, c, 0, b, b + 0x80000, LMU_DEBUG);
        dlmu_read_region(s, c, 1, b, b + 64, 1);
        qtest_writel(s, CPU_MEM_PROT(c, 1), 0x10c);
        qtest_writel(s, CPU_MEM_PROT(c, 1), 0x109);
        qtest_writel(s, CPU_MEM_CFG(c, 1) + 8, 0);
        g_assert_cmphex(qtest_read_attrs(s, b, 4, cpu, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x76543210);
        qtest_writel(s, CPU_MEM_PROT(c, 1), 0x10c);
        g_assert_cmphex(qtest_read_attrs(s, b, 4, cpu, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(s, c, b, 0x3001);
    }
    qtest_quit(s);
}

static void test_dlmu_read_smu(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 17 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        dlmu_read_clear(s, c);
    }
    /* CPU capture is independent of the SMU START filter. */
    g_assert_cmphex(qtest_read_attrs(s, DLMU_RAM(0), 4, master, &value), ==, MEMTX_ERROR);
    dlmu_read_expect(s, 0, DLMU_RAM(0), 0x3221);
    for (unsigned u = 0; u < 2; u++) {
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, 0) + 0x18) & 2, ==, 0);
        qtest_writel(s, SMU_SAFE(u), 0);
    }
    qtest_writel(s, CPU_BASE(0) + 0x19024, 0);
    for (unsigned c = 0; c < 6; c++) {
        uint32_t addr = DLMU_RAM(c) + 64;

        g_assert_cmphex(qtest_read_attrs(s, addr, 4, master, &value), ==, MEMTX_ERROR);
        for (unsigned u = 0; u < 2; u++) {
            for (unsigned g = 0; g < 6; g++) {
                g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, g) + 0x18) & 2, ==, g == c ? 2 : 0);
            }
        }
        cpu_integrity_smu_clear(s, c);
        g_assert_cmphex(qtest_read_attrs(s, addr + 64, 4, master, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(s, c, addr, 0x3221);
        qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
        for (unsigned u = 0; u < 2; u++) {
            g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, c) + 0x18) & 2, ==, 2);
        }
        cpu_integrity_smu_clear(s, c);
        qtest_clock_step(s, 1000);
    }
    qtest_quit(s);
}

static void test_dlmu_read_kernel(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 0 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        dlmu_read_clear(s, c);
        g_assert_cmphex(qtest_read_attrs(s, DLMU_RAM(c), 4, master, &value), ==, MEMTX_ERROR);
        qtest_writel(s, CPU_BASE(c) + 0xd000, 1);
        qtest_writel(s, CPU_BASE(c) + 0xd004, 1);
        wait_kernel_reset(s, c, 4);
        dlmu_read_expect(s, c, 0, 0);
        g_assert_cmphex(qtest_read_attrs(s, DLMU_RAM(c), 4, master, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(s, c, DLMU_RAM(c), 0x3001);
    }
    qtest_quit(s);
}

static void test_dlmu_read_reset(gconstpointer opaque)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        qtest_writel(s, DLMU_RAM(c), 0xaabbcc00 + c);
        dlmu_read_clear(s, c);
        g_assert_cmphex(qtest_read_attrs(s, DLMU_RAM(c), 4, master, &value), ==, MEMTX_ERROR);
    }
    dma_debug_reset_request(s, GPOINTER_TO_INT(opaque));
    for (unsigned c = 0; c < 6; c++) {
        dlmu_read_expect(s, c, 0, 0);
        g_assert_cmphex(qtest_read_attrs(s, DLMU_RAM(c), 4, master, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0xaabbcc00 + c);
    }
    qtest_quit(s);
}

static void test_dlmu_read_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_DLMU_READ_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_DLMU_READ_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-dlmu-read-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_DLMU_READ_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs master = { .requester_id = 16 };
    uint64_t value;

    for (unsigned u = 0; u < 2; u++) {
        qtest_writel(from, SMU_SAFE(u), 0);
        qtest_writel(to, SMU_SAFE(u), 0);
    }
    for (unsigned c = 0; c < 6; c++) {
        uint32_t addr = DLMU_RAM(c) + 0x20000040;

        qtest_writel(from, addr, 0x12345600 + c);
        dlmu_read_clear(from, c);
        dlmu_read_region(from, c, 0, DLMU_RAM(c), DLMU_RAM(c) + 0x80000, LMU_DEBUG);
        g_assert_cmphex(qtest_read_attrs(from, addr, 4, master, &value), ==,
                        legacy ? MEMTX_OK : MEMTX_ERROR);
        if (!legacy) {
            cpu_integrity_smu_clear(from, c);
        }
        dlmu_read_clear(to, c);
        g_assert_cmphex(qtest_read_attrs(to, DLMU_RAM(c), 4, master, &value), ==, MEMTX_ERROR);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned c = 0; c < 6; c++) {
        uint32_t addr = DLMU_RAM(c) + 0x20000040;

        dlmu_read_expect(to, c, legacy ? 0 : addr, legacy ? 0 : 0x3201);
        g_assert_cmphex(qtest_readl(to, addr), ==, 0x12345600 + c);
        for (unsigned u = 0; u < 2; u++) {
            g_assert_cmphex(qtest_readl(to, SMU_GROUP(u, c) + 0x18) & 2, ==, 0);
        }
        qtest_writel(to, CPU_BASE(c) + 0x19024, 0);
        g_assert_cmphex(qtest_read_attrs(to, addr, 4, master, &value), ==, MEMTX_ERROR);
        dlmu_read_expect(to, c, addr, 0x3201);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

static void test_dlmu_read_dma(gconstpointer opaque)
{
    bool deny = GPOINTER_TO_INT(opaque);

    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned c = 0; c < 6; c++) {
            QTestState *s = dma_power_test_init();
            uint64_t base = 0xf4410000ULL + unit * 0x4000;
            unsigned tag = unit ? 32 : 16;
            uint32_t addr = DLMU_RAM(c) + 64 + (c & 1 ? 0x20000000 : 0);

            qtest_writel(s, base, 0);
            qtest_writel(s, addr, 0x12345678);
            dma_test_config(s, base, 0, 1 | (2u << 21), 0x08000088);
            qtest_writel(s, base + 0x2008, addr);
            dlmu_read_clear(s, c);
            dlmu_read_region(s, c, 0, DLMU_RAM(c), DLMU_RAM(c) + 0x80000,
                             LMU_DEBUG | (deny ? 0 : 1ULL << tag));
            qtest_writel(s, base + 0x201c, 1u << 31);
            qtest_clock_step(s, 10000);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, deny ? 0 : 0x12345678);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, deny ? 0x10000 : 0);
            dlmu_read_expect(s, c, deny ? addr : 0, deny ? 0x3001 | (tag << 5) : 0);
            qtest_quit(s);
        }
    }
}

static void test_dlmu_read_geth(gconstpointer opaque)
{
    unsigned denied = GPOINTER_TO_INT(opaque);
    QTestState *s = dma_power_test_init();
    uint8_t packet[64], received[64];
    const uint32_t buffers[] = { 0x90000100, 0xb0000200, 0x90000300, 0xb0000400 };

    geth_test_packet(packet);
    geth_test_config(s, true, 1);
    qtest_writel(s, GETH_CH(0) + 0x14, buffers[0]);
    qtest_writel(s, GETH_CH(0) + 0x24, buffers[0]);
    qtest_writel(s, GETH_CH(1) + 0x1c, buffers[2]);
    qtest_writel(s, GETH_CH(1) + 0x2c, buffers[2] + 48);
    qtest_memwrite(s, buffers[1], packet, sizeof(packet));
    geth_test_desc(s, buffers[0], buffers[1], 0, 0x80000040, 0xb0000040);
    geth_test_desc(s, buffers[2], buffers[3], 0, 0, 0xc0000000);
    dlmu_read_clear(s, 0);
    for (unsigned r = 0; r < 4; r++) {
        uint64_t tag = 1ULL << (r < 2 ? 48 : 49);
        uint32_t normalized = buffers[r] & ~0x20000000u;

        dlmu_read_region(s, 0, r, normalized, normalized + 64,
                         LMU_DEBUG | (denied == r + 1 ? 0 : tag));
    }
    qtest_writel(s, GETH_CH(0) + 0x24, buffers[0] + 16);
    qtest_clock_step(s, 10000);
    if (denied == 1 || denied == 2) {
        g_assert_true(qtest_readl(s, GETH_CH(0) + 0x60) & 0x1000);
        g_assert_true(qtest_readl(s, buffers[0] + 12) & 0x80000000);
    } else if (denied == 3) {
        g_assert_true(qtest_readl(s, GETH_CH(1) + 0x60) & 0x1000);
    } else {
        qtest_memread(s, buffers[3], received, sizeof(received));
        g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
        g_assert_false(qtest_readl(s, GETH_CH(0) + 0x60) & 0x1000);
        g_assert_false(qtest_readl(s, GETH_CH(1) + 0x60) & 0x1000);
        g_assert_cmphex(qtest_readl(s, buffers[0] + 12) & 0x80000000, ==, 0);
        g_assert_cmphex(qtest_readl(s, buffers[2] + 12) & 0x80000000, ==, 0);
    }
    dlmu_read_expect(s, 0, denied ? buffers[denied - 1] : 0,
                     denied ? (denied == 3 ? 0x3621 : 0x3601) : 0);
    qtest_quit(s);
}

/* Native DSPR reads: target CPU records, aliases and master attributes. */
#define DSPR_RAM(c) (0x70000000ULL - (c) * 0x10000000)

static void dspr_read_region(QTestState *s, unsigned core, unsigned region,
                             uint32_t lower, uint32_t upper, uint64_t reads)
{
    uint32_t words[] = { 1u << 28, 0, reads, reads >> 32,
                        0x00ff00ff, 0x00ff00ff, lower, upper };
    qtest_writel(s, CPU_MEM_PROT(core, 0), region << 8);
    for (unsigned w = 0; w < 8; w++) {
        qtest_writel(s, CPU_MEM_CFG(core, 0) + w * 4, words[w]);
    }
}

static void dspr_read_clear(QTestState *s, unsigned core)
{
    for (unsigned r = 0; r < 16; r++) {
        dspr_read_region(s, core, r, 0, 0, 0);
    }
}

static void dspr_read_expect(QTestState *s, unsigned core,
                             uint32_t address, uint32_t status)
{
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19020), ==, address);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19024), ==, status);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19210), ==, 0);
    g_assert_cmphex(qtest_readl(s, CPU_BASE(core) + 0x19214), ==, 0);
}

static void test_dspr_read_basic(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 0 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = DSPR_RAM(c) + 64;

        qtest_writel(s, address, 0x12345678 + c);
        dspr_read_clear(s, c);
        dspr_read_region(s, c, 0, DSPR_RAM(c), DSPR_RAM(c) + 0x3c000, LMU_DEBUG);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, cpu, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, address, 0x3001);
        g_assert_cmphex(qtest_readl(s, address), ==, 0x12345678 + c);
        dspr_read_region(s, c, 15, DSPR_RAM(c), DSPR_RAM(c) + 0x3c000, 1);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, cpu, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x12345678 + c);
    }
    qtest_quit(s);
}

static void test_dspr_read_tags(void)
{
    QTestState *s = dma_power_test_init();

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = DSPR_RAM(c);

        qtest_writel(s, address, 0x98765432);
        dspr_read_clear(s, c);
        for (unsigned tag = 0; tag < 64; tag++) {
            MemTxAttrs yes = { .requester_id = tag };
            MemTxAttrs no = { .requester_id = (tag + 1) & 63 };
            uint64_t value;

            dspr_read_region(s, c, 7, address, address + 64, 1ULL << tag);
            qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
            g_assert_cmphex(qtest_read_attrs(s, address, 4, yes, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0x98765432);
            g_assert_cmphex(qtest_read_attrs(s, address, 4, no, &value), ==, MEMTX_ERROR);
            dspr_read_expect(s, c, address, 0x3001 | (((tag + 1) & 63) << 5));
        }
    }
    qtest_quit(s);
}

static void test_dspr_read_attributes(void)
{
    QTestState *s = dma_power_test_init();
    uint32_t address = DSPR_RAM(5) + 0x100;

    qtest_writel(s, address, 0x12345678);
    dspr_read_clear(s, 5);
    dspr_read_region(s, 5, 3, address, address + 64, UINT64_MAX);
    qtest_writel(s, CPU_MEM_CFG(5, 0) + 16, 0x00ff0004); /* read VM2 */
    qtest_writel(s, CPU_MEM_CFG(5, 0) + 20, 0x00ff0080); /* read PRS7 */
    for (unsigned pid = 0; pid < 256; pid++) {
        MemTxAttrs attrs = { .requester_id = 49, .pid = pid };
        bool allowed = (!(pid & 8) || (pid & 7) == 2) &&
                       (!(pid & 128) || ((pid >> 4) & 7) == 7);
        uint64_t value;
        uint32_t info = 0x3621 | ((pid & 8) ? ((pid & 15) << 24) : 0) |
                               ((pid & 128) ? ((pid & 240) << 16) : 0);

        qtest_writel(s, CPU_BASE(5) + 0x19024, 0);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, attrs, &value), ==,
                        allowed ? MEMTX_OK : MEMTX_ERROR);
        if (allowed) {
            g_assert_cmphex(value, ==, 0x12345678);
            g_assert_cmphex(qtest_readl(s, CPU_BASE(5) + 0x19024) & 1, ==, 0);
        } else {
            dspr_read_expect(s, 5, address, info);
        }
    }
    qtest_quit(s);
}

static void test_dspr_read_first_latch(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16, .pid = 0xeb };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = DSPR_RAM(c);

        dspr_read_clear(s, c);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, master, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, address, 0x0be03201);
        qtest_writel(s, CPU_BASE(c) + 0x19020, 0x12345678);
        qtest_writel(s, CPU_BASE(c) + 0x19024, UINT32_MAX);
        g_assert_cmphex(qtest_read_attrs(s, address + 64, 4, master, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, address, 0x0be03201);
        qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
        dspr_read_expect(s, c, address, 0x0be03200);
        g_assert_cmphex(qtest_read_attrs(s, address + 64, 4, master, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, address + 64, 0x0be03201);
    }
    qtest_quit(s);
}

static void test_dspr_read_bounds(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 0 };

    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = DSPR_RAM(c);
        uint64_t value;

        dspr_read_clear(s, c);
        dspr_read_region(s, c, 15, b + 64, b + 128, 1);
        dspr_read_region(s, c, 7, b + 64, b + 128, 0);
        for (unsigned size = 1; size <= 8; size *= 2) {
            uint64_t mask = UINT64_MAX >> (64 - size * 8);
            uint32_t addr = b + 128 - size;

            g_assert_cmphex(qtest_write_attrs(s, addr, size,
                (MemTxAttrs) { .requester_id = 28 }, 0x123456789abcdef0ULL), ==, MEMTX_OK);
            g_assert_cmphex(qtest_read_attrs(s, addr, size, cpu, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0x123456789abcdef0ULL & mask);
            qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
            g_assert_cmphex(qtest_read_attrs(s, b + 128, size, cpu, &value), ==, MEMTX_ERROR);
            dspr_read_expect(s, c, b + 128, 0x3001);
            qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
            g_assert_cmphex(qtest_read_attrs(s, b + 64 - size, size, cpu, &value), ==, MEMTX_ERROR);
            dspr_read_expect(s, c, b + 64 - size, 0x3001);
        }
        /* An inverted region must not wrap into an allow-all grant. */
        dspr_read_region(s, c, 15, b + 128, b + 64, 1);
        g_assert_cmphex(qtest_read_attrs(s, b + 64, 4, cpu, &value), ==, MEMTX_ERROR);
    }
    qtest_quit(s);
}


static void test_dspr_read_bit29(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = DSPR_RAM(c);
        uint32_t wrong = address ^ 0x20000000u;

        qtest_writel(s, address, 0x31415926 + c);
        dspr_read_clear(s, c);
        dspr_read_region(s, c, 0, wrong, wrong + 64, UINT64_MAX);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, master, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, address, 0x3201);
        dspr_read_region(s, c, 15, address, address + 64, 1ULL << 16);
        g_assert_cmphex(qtest_read_attrs(s, address, 4, master, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x31415926 + c);
    }
    qtest_quit(s);
}

static void test_dspr_read_shadow(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs cpu = { .requester_id = 0 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t b = DSPR_RAM(c);

        qtest_writel(s, b, 0x76543210);
        dspr_read_clear(s, c);
        dspr_read_region(s, c, 0, b, b + 0x3c000, LMU_DEBUG);
        dspr_read_region(s, c, 1, b, b + 64, 1);
        qtest_writel(s, CPU_MEM_PROT(c, 0), 0x10c);
        qtest_writel(s, CPU_MEM_PROT(c, 0), 0x109);
        qtest_writel(s, CPU_MEM_CFG(c, 0) + 8, 0);
        g_assert_cmphex(qtest_read_attrs(s, b, 4, cpu, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x76543210);
        qtest_writel(s, CPU_MEM_PROT(c, 0), 0x10c);
        g_assert_cmphex(qtest_read_attrs(s, b, 4, cpu, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, b, 0x3001);
    }
    qtest_quit(s);
}

static void test_dspr_read_smu(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 17 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        dspr_read_clear(s, c);
    }
    /* CPU capture is independent of the SMU START filter. */
    g_assert_cmphex(qtest_read_attrs(s, DSPR_RAM(0), 4, master, &value), ==, MEMTX_ERROR);
    dspr_read_expect(s, 0, DSPR_RAM(0), 0x3221);
    for (unsigned u = 0; u < 2; u++) {
        g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, 0) + 0x18) & 2, ==, 0);
        qtest_writel(s, SMU_SAFE(u), 0);
    }
    qtest_writel(s, CPU_BASE(0) + 0x19024, 0);
    for (unsigned c = 0; c < 6; c++) {
        uint32_t addr = DSPR_RAM(c) + 64;

        g_assert_cmphex(qtest_read_attrs(s, addr, 4, master, &value), ==, MEMTX_ERROR);
        for (unsigned u = 0; u < 2; u++) {
            for (unsigned g = 0; g < 6; g++) {
                g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, g) + 0x18) & 2, ==, g == c ? 2 : 0);
            }
        }
        cpu_integrity_smu_clear(s, c);
        g_assert_cmphex(qtest_read_attrs(s, addr + 64, 4, master, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, addr, 0x3221);
        qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
        for (unsigned u = 0; u < 2; u++) {
            g_assert_cmphex(qtest_readl(s, SMU_GROUP(u, c) + 0x18) & 2, ==, 2);
        }
        cpu_integrity_smu_clear(s, c);
        qtest_clock_step(s, 1000);
    }
    qtest_quit(s);
}

static void test_dspr_read_kernel(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 0 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        dspr_read_clear(s, c);
        g_assert_cmphex(qtest_read_attrs(s, DSPR_RAM(c), 4, master, &value), ==, MEMTX_ERROR);
        qtest_writel(s, CPU_BASE(c) + 0xd000, 1);
        qtest_writel(s, CPU_BASE(c) + 0xd004, 1);
        wait_kernel_reset(s, c, 4);
        dspr_read_expect(s, c, 0, 0);
        g_assert_cmphex(qtest_read_attrs(s, DSPR_RAM(c), 4, master, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, DSPR_RAM(c), 0x3001);
    }
    qtest_quit(s);
}

static void test_dspr_read_reset(gconstpointer opaque)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        qtest_writel(s, DSPR_RAM(c), 0xaabbcc00 + c);
        dspr_read_clear(s, c);
        g_assert_cmphex(qtest_read_attrs(s, DSPR_RAM(c), 4, master, &value), ==, MEMTX_ERROR);
    }
    dma_debug_reset_request(s, GPOINTER_TO_INT(opaque));
    for (unsigned c = 0; c < 6; c++) {
        dspr_read_expect(s, c, 0, 0);
        g_assert_cmphex(qtest_read_attrs(s, DSPR_RAM(c), 4, master, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0xaabbcc00 + c);
    }
    qtest_quit(s);
}

static void test_dspr_read_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_DSPR_READ_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_DSPR_READ_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-dspr-read-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_DSPR_READ_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs master = { .requester_id = 16 };
    uint64_t value;

    for (unsigned u = 0; u < 2; u++) {
        qtest_writel(from, SMU_SAFE(u), 0);
        qtest_writel(to, SMU_SAFE(u), 0);
    }
    for (unsigned c = 0; c < 6; c++) {
        uint32_t addr = DSPR_RAM(c) + 64;

        qtest_writel(from, addr, 0x12345600 + c);
        dspr_read_clear(from, c);
        dspr_read_region(from, c, 0, DSPR_RAM(c), DSPR_RAM(c) + 0x3c000, LMU_DEBUG);
        g_assert_cmphex(qtest_read_attrs(from, addr, 4, master, &value), ==,
                        legacy ? MEMTX_OK : MEMTX_ERROR);
        if (!legacy) {
            cpu_integrity_smu_clear(from, c);
        }
        dspr_read_clear(to, c);
        g_assert_cmphex(qtest_read_attrs(to, DSPR_RAM(c), 4, master, &value), ==, MEMTX_ERROR);
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned c = 0; c < 6; c++) {
        uint32_t addr = DSPR_RAM(c) + 64;

        dspr_read_expect(to, c, legacy ? 0 : addr, legacy ? 0 : 0x3201);
        g_assert_cmphex(qtest_readl(to, addr), ==, 0x12345600 + c);
        for (unsigned u = 0; u < 2; u++) {
            g_assert_cmphex(qtest_readl(to, SMU_GROUP(u, c) + 0x18) & 2, ==, 0);
        }
        qtest_writel(to, CPU_BASE(c) + 0x19024, 0);
        g_assert_cmphex(qtest_read_attrs(to, addr, 4, master, &value), ==, MEMTX_ERROR);
        dspr_read_expect(to, c, addr, 0x3201);
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

static void test_dspr_read_dma(gconstpointer opaque)
{
    bool deny = GPOINTER_TO_INT(opaque);

    for (unsigned unit = 0; unit < 2; unit++) {
        for (unsigned c = 0; c < 6; c++) {
            QTestState *s = dma_power_test_init();
            uint64_t base = 0xf4410000ULL + unit * 0x4000;
            unsigned tag = unit ? 32 : 16;
            uint32_t addr = DSPR_RAM(c) + 64;

            qtest_writel(s, base, 0);
            qtest_writel(s, addr, 0x12345678);
            dma_test_config(s, base, 0, 1 | (2u << 21), 0x08000088);
            qtest_writel(s, base + 0x2008, addr);
            dspr_read_clear(s, c);
            dspr_read_region(s, c, 0, DSPR_RAM(c), DSPR_RAM(c) + 0x3c000,
                             LMU_DEBUG | (deny ? 0 : 1ULL << tag));
            qtest_writel(s, base + 0x201c, 1u << 31);
            qtest_clock_step(s, 10000);
            g_assert_cmphex(qtest_readl(s, 0xb0480100), ==, deny ? 0 : 0x12345678);
            g_assert_cmphex(qtest_readl(s, base + 0x1048), ==, deny ? 0x10000 : 0);
            dspr_read_expect(s, c, deny ? addr : 0, deny ? 0x3001 | (tag << 5) : 0);
            qtest_quit(s);
        }
    }
}

static void test_dspr_read_geth(gconstpointer opaque)
{
    unsigned denied = GPOINTER_TO_INT(opaque);
    QTestState *s = dma_power_test_init();
    uint8_t packet[64], received[64];
    const uint32_t buffers[] = { 0x70000100, 0x70000200, 0x70000300, 0x70000400 };

    geth_test_packet(packet);
    geth_test_config(s, true, 1);
    qtest_writel(s, GETH_CH(0) + 0x14, buffers[0]);
    qtest_writel(s, GETH_CH(0) + 0x24, buffers[0]);
    qtest_writel(s, GETH_CH(1) + 0x1c, buffers[2]);
    qtest_writel(s, GETH_CH(1) + 0x2c, buffers[2] + 48);
    qtest_memwrite(s, buffers[1], packet, sizeof(packet));
    geth_test_desc(s, buffers[0], buffers[1], 0, 0x80000040, 0xb0000040);
    geth_test_desc(s, buffers[2], buffers[3], 0, 0, 0xc0000000);
    dspr_read_clear(s, 0);
    for (unsigned r = 0; r < 4; r++) {
        uint64_t tag = 1ULL << (r < 2 ? 48 : 49);
        uint32_t normalized = buffers[r];

        dspr_read_region(s, 0, r, normalized, normalized + 64,
                         LMU_DEBUG | (denied == r + 1 ? 0 : tag));
    }
    qtest_writel(s, GETH_CH(0) + 0x24, buffers[0] + 16);
    qtest_clock_step(s, 10000);
    if (denied == 1 || denied == 2) {
        g_assert_true(qtest_readl(s, GETH_CH(0) + 0x60) & 0x1000);
        g_assert_true(qtest_readl(s, buffers[0] + 12) & 0x80000000);
    } else if (denied == 3) {
        g_assert_true(qtest_readl(s, GETH_CH(1) + 0x60) & 0x1000);
    } else {
        qtest_memread(s, buffers[3], received, sizeof(received));
        g_assert_cmpmem(received, sizeof(received), packet, sizeof(packet));
        g_assert_false(qtest_readl(s, GETH_CH(0) + 0x60) & 0x1000);
        g_assert_false(qtest_readl(s, GETH_CH(1) + 0x60) & 0x1000);
        g_assert_cmphex(qtest_readl(s, buffers[0] + 12) & 0x80000000, ==, 0);
        g_assert_cmphex(qtest_readl(s, buffers[2] + 12) & 0x80000000, ==, 0);
    }
    dspr_read_expect(s, 0, denied ? buffers[denied - 1] : 0,
                     denied ? (denied == 3 ? 0x3621 : 0x3601) : 0);
    qtest_quit(s);
}

static void test_dspr_read_debug_local(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs debug = { .debug = true };
    MemTxAttrs cpu = { .requester_id = 0 };
    uint64_t value;

    qtest_writel(s, 0xd0000040, 0xdecafbad);
    dspr_read_clear(s, 0);
    g_assert_cmphex(qtest_read_attrs(s, 0xd0000040, 4, debug, &value), ==, MEMTX_ERROR);
    dspr_read_expect(s, 0, 0x70000040, 0x3381);
    qtest_writel(s, CPU_BASE(0) + 0x19024, 0);
    dspr_read_region(s, 0, 15, 0x70000040, 0x70000080, LMU_DEBUG);
    g_assert_cmphex(qtest_read_attrs(s, 0xd0000040, 4, debug, &value), ==, MEMTX_OK);
    g_assert_cmphex(value, ==, 0xdecafbad);
    /* The debug view must not let an injected CPU TAG claim the DMI path. */
    g_assert_cmphex(qtest_read_attrs(s, 0xd0000040, 4, cpu, &value), ==, MEMTX_ERROR);
    dspr_read_expect(s, 0, 0x70000040, 0x3001);
    qtest_quit(s);
}

static void test_dspr_read_bank_end(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 32 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t end = DSPR_RAM(c) + 0x3c000;

        qtest_writel(s, end - 4, 0xfedcba98);
        dspr_read_clear(s, c);
        dspr_read_region(s, c, 15, end - 64, end, 1ULL << 32);
        g_assert_cmphex(qtest_read_attrs(s, end - 4, 4, master, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0xfedcba98);
        g_assert_cmphex(qtest_read_attrs(s, end - 65, 1, master, &value), ==, MEMTX_ERROR);
        dspr_read_expect(s, c, end - 65, 0x3401);
        /* Outside the implemented bank is a decode failure, not a region. */
        qtest_writel(s, CPU_BASE(c) + 0x19024, 0);
        g_assert_cmphex(qtest_read_attrs(s, end, 4, master, &value), ==, MEMTX_DECODE_ERROR);
        dspr_read_expect(s, c, end - 65, 0x3400);
    }
    qtest_quit(s);
}

/* TC4Dx UM 150/236: eight 128 KiB slots, with unchanged physical PSPR. */
#define PSPR_RAM(c) (0x70100000ULL - (c) * 0x10000000)

static void pspr_alias_enable(QTestState *s, unsigned core, bool enabled)
{
    qtest_writel(s, CPU_BASE(core) + 0x19400,
                enabled ? 0xffffffdf : UINT32_MAX);
}

static void test_pspr_alias_basic(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = PSPR_RAM(c) + 0x40;

        qtest_writel(s, address, 0x12345600 + c);
        pspr_alias_enable(s, c, true);
        for (unsigned alias = 0; alias < 8; alias++) {
            g_assert_cmphex(qtest_read_attrs(s, address + alias * 0x20000,
                            4, master, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0x12345600 + c);
        }
    }
    qtest_quit(s);
}

static void test_pspr_alias_toggle(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 32 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t address = PSPR_RAM(c) + 0x80;

        g_assert_cmphex(qtest_readl(s, CPU_BASE(c) + 0x19400), ==, UINT32_MAX);
        for (unsigned alias = 1; alias < 8; alias++) {
            uint32_t mirror = address + alias * 0x20000;

            g_assert_cmphex(qtest_read_attrs(s, mirror, 4, master, &value), ==, MEMTX_DECODE_ERROR);
            pspr_alias_enable(s, c, true);
            g_assert_cmphex(qtest_write_attrs(s, mirror, 4, master, 0xabcd0000 + alias), ==, MEMTX_OK);
            g_assert_cmphex(qtest_readl(s, address), ==, 0xabcd0000 + alias);
            pspr_alias_enable(s, c, false);
            g_assert_cmphex(qtest_write_attrs(s, mirror, 4, master, 0), ==, MEMTX_DECODE_ERROR);
            g_assert_cmphex(qtest_read_attrs(s, mirror, 4, master, &value), ==, MEMTX_DECODE_ERROR);
            g_assert_cmphex(qtest_readl(s, address), ==, 0xabcd0000 + alias);
        }
    }
    qtest_quit(s);
}

static void test_pspr_alias_holes(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 49 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        pspr_alias_enable(s, c, true);
        for (unsigned alias = 0; alias < 8; alias++) {
            uint32_t base = PSPR_RAM(c) + alias * 0x20000;

            qtest_writel(s, base + 0xfffc, 0x76543210);
            g_assert_cmphex(qtest_read_attrs(s, base + 0xfffc, 4, master, &value), ==, MEMTX_OK);
            g_assert_cmphex(value, ==, 0x76543210);
            g_assert_cmphex(qtest_read_attrs(s, base + 0x10000, 4, master, &value), ==, MEMTX_DECODE_ERROR);
            g_assert_cmphex(qtest_read_attrs(s, base + 0x1fffc, 4, master, &value), ==, MEMTX_DECODE_ERROR);
        }
        g_assert_cmphex(qtest_read_attrs(s, PSPR_RAM(c) + 0x100000,
                        4, master, &value), ==, MEMTX_DECODE_ERROR);
    }
    qtest_quit(s);
}

static void test_pspr_alias_local(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 28 };
    uint64_t value;

    for (unsigned alias = 0; alias < 8; alias++) {
        pspr_alias_enable(s, 0, true);
        qtest_writel(s, 0xc0000100 + alias * 0x20000, 0xaabbcc00 + alias);
        for (unsigned check = 0; check < 8; check++) {
            g_assert_cmphex(qtest_readl(s, PSPR_RAM(0) + 0x100 + check * 0x20000), ==, 0xaabbcc00 + alias);
        }
        pspr_alias_enable(s, 0, false);
        g_assert_cmphex(qtest_read_attrs(s, 0xc0020100, 4, master, &value), ==, MEMTX_DECODE_ERROR);
        g_assert_cmphex(qtest_readl(s, 0xc0000100), ==, 0xaabbcc00 + alias);
    }
    qtest_quit(s);
}

static void test_pspr_alias_isolation(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 0 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        qtest_writel(s, PSPR_RAM(c), 0x11110000 + c);
    }
    for (unsigned enabled = 0; enabled < 6; enabled++) {
        pspr_alias_enable(s, enabled, true);
        for (unsigned c = 0; c < 6; c++) {
            g_assert_cmphex(qtest_read_attrs(s, PSPR_RAM(c) + 0x20000,
                4, master, &value), ==, c == enabled ? MEMTX_OK : MEMTX_DECODE_ERROR);
            if (c == enabled) {
                g_assert_cmphex(value, ==, 0x11110000 + c);
            }
        }
        pspr_alias_enable(s, enabled, false);
    }
    qtest_quit(s);
}

static void test_pspr_alias_compat_width(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 0 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        uint32_t reg = CPU_BASE(c) + 0x19400;

        qtest_writel(s, PSPR_RAM(c), 0x87654321);
        qtest_writeb(s, reg, 0xdf);
        g_assert_cmphex(qtest_read_attrs(s, PSPR_RAM(c) + 0x40000,
                        4, master, &value), ==, MEMTX_OK);
        g_assert_cmphex(value, ==, 0x87654321);
        qtest_writeb(s, reg + 1, 0);
        g_assert_cmphex(qtest_readl(s, reg), ==, 0xfffffcdf);
        g_assert_cmphex(qtest_read_attrs(s, PSPR_RAM(c) + 0x40000,
                        4, master, &value), ==, MEMTX_OK);
        qtest_writew(s, reg, 0xffff);
        g_assert_cmphex(qtest_read_attrs(s, PSPR_RAM(c) + 0x40000,
                        4, master, &value), ==, MEMTX_DECODE_ERROR);
    }
    qtest_quit(s);
}

static void test_pspr_alias_kernel(void)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        qtest_writel(s, PSPR_RAM(c), 0x76540000 + c);
        pspr_alias_enable(s, c, true);
        qtest_writel(s, CPU_BASE(c) + 0xd000, 1);
        qtest_writel(s, CPU_BASE(c) + 0xd004, 1);
        wait_kernel_reset(s, c, 4);
        g_assert_cmphex(qtest_readl(s, CPU_BASE(c) + 0x19400), ==, UINT32_MAX);
        g_assert_cmphex(qtest_read_attrs(s, PSPR_RAM(c) + 0x20000,
                        4, master, &value), ==, MEMTX_DECODE_ERROR);
        g_assert_cmphex(qtest_readl(s, PSPR_RAM(c)), ==, 0x76540000 + c);
        pspr_alias_enable(s, c, true);
        g_assert_cmphex(qtest_readl(s, PSPR_RAM(c) + 0x20000), ==, 0x76540000 + c);
    }
    qtest_quit(s);
}

static void test_pspr_alias_reset(gconstpointer opaque)
{
    QTestState *s = dma_power_test_init();
    MemTxAttrs master = { .requester_id = 16 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        qtest_writel(s, PSPR_RAM(c), 0x11220000 + c);
        pspr_alias_enable(s, c, true);
    }
    dma_debug_reset_request(s, GPOINTER_TO_INT(opaque));
    for (unsigned c = 0; c < 6; c++) {
        g_assert_cmphex(qtest_readl(s, CPU_BASE(c) + 0x19400), ==, UINT32_MAX);
        for (unsigned alias = 1; alias < 8; alias++) {
            g_assert_cmphex(qtest_read_attrs(s, PSPR_RAM(c) + alias * 0x20000,
                            4, master, &value), ==, MEMTX_DECODE_ERROR);
        }
        g_assert_cmphex(qtest_readl(s, PSPR_RAM(c)), ==, 0x11220000 + c);
    }
    qtest_quit(s);
}

static void test_pspr_alias_migration(gconstpointer opaque)
{
    bool legacy = GPOINTER_TO_INT(opaque);
    if (legacy && !g_getenv("QTEST_QEMU_BINARY_PSPR_ALIAS_OLD")) {
        g_test_skip("QTEST_QEMU_BINARY_PSPR_ALIAS_OLD is required");
        return;
    }
    g_autofree char *dir = g_dir_make_tmp("tc4z-pspr-alias-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "migration.sock", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    QTestState *from = tc4z_migration_source_init(legacy ? "QTEST_QEMU_BINARY_PSPR_ALIAS_OLD" : NULL,
        "-machine tc4z -nic none -global tc4z-soc.watchdog-boot-firmware=off", NULL, true);
    QTestState *to = qtest_init("-machine tc4z -nic none -incoming defer "
                               "-global tc4z-soc.watchdog-boot-firmware=off");
    MemTxAttrs master = { .requester_id = 32 };
    uint64_t value;

    for (unsigned c = 0; c < 6; c++) {
        qtest_writel(from, PSPR_RAM(c), 0x67890000 + c);
        pspr_alias_enable(from, c, c & 1);
        pspr_alias_enable(to, c, !(c & 1));
    }
    qtest_clock_set(to, qtest_clock_step(from, 1));
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming', 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    tc4z_wait_migration(from);
    tc4z_wait_migration(to);
    for (unsigned c = 0; c < 6; c++) {
        g_assert_cmphex(qtest_readl(to, PSPR_RAM(c)), ==, 0x67890000 + c);
        for (unsigned alias = 1; alias < 8; alias++) {
            g_assert_cmphex(qtest_read_attrs(to, PSPR_RAM(c) + alias * 0x20000,
                            4, master, &value), ==, c & 1 ? MEMTX_OK : MEMTX_DECODE_ERROR);
            if (c & 1) {
                g_assert_cmphex(value, ==, 0x67890000 + c);
            }
        }
    }
    qtest_quit(from);
    qtest_quit(to);
    g_rmdir(dir);
}

/*
 * TC49 CycurHSM bridge: rejected operations must finish, not strand the host
 * in its IRQ-masked wait loop. These tests do not claim crypto support.
 */
static QTestState *tc49_hsm_test_init(void)
{
    QTestState *s = qtest_init("-machine tc49 "
                              "-global tc4z-soc.watchdog-boot-firmware=off");

    wtu_config(s, 0, 0xfffc0001);
    wtu_config(s, 7, 0xfffc0001);
    return s;
}

static void tc49_hsm_request(QTestState *s, unsigned slot, uint32_t bits,
                             uint32_t data)
{
    uint64_t host = 0x1003bd00 + slot * 64;
    uint64_t hsm = 0x1003bf80 + slot * 12;
    uint32_t flags = qtest_readl(s, host) ^ bits;

    qtest_writel(s, host + 8, data);
    qtest_writel(s, host, flags);
    qtest_writel(s, bits & (1u << 23) ? 0xf00308a4 : 0xf00308a0, 1u << 29);
    qtest_clock_step(s, 200000);
    g_assert_cmphex(qtest_readl(s, hsm), ==, flags);
}

static void tc49_hsm_config(QTestState *s, unsigned slot, uint32_t ports,
                            uint32_t count)
{
    uint32_t config = 0xb0401000;

    qtest_writel(s, config, 0x8000f201);
    qtest_writel(s, config + 4, 2);
    qtest_writel(s, config + 16, ports);
    qtest_writel(s, config + 40, count);
    tc49_hsm_request(s, slot, 1u << 27, config);
}

static void test_tc49_hsm_completion(void)
{
    QTestState *s = tc49_hsm_test_init();
    uint32_t ports = 0xb0402000, job = ports + 16;

    tc49_hsm_config(s, 0, ports, 2);
    for (unsigned n = 0; n < 4; n++) {
        qtest_writel(s, job, 4); /* HSM_STATUS_TRANSMIT_JOB */
        qtest_writel(s, job + 4, 0);
        qtest_writel(s, job + 8, 0);
        qtest_writel(s, job + 12, 0xdeadbeef);
        tc49_hsm_request(s, 0, 1u << (n < 2 ? 25 : 23), 1);
        g_assert_cmphex(qtest_readl(s, job), ==, 3); /* COMPLETE */
        g_assert_cmphex(qtest_readl(s, job + 4), ==, 0x80001208);
        g_assert_cmphex(qtest_readl(s, job + 8), ==, 0x80001208);
        g_assert_cmphex(qtest_readl(s, job + 12), ==, 0xdeadbeef);
        g_assert_cmphex(qtest_readl(s, ports), ==, 0);
    }
    qtest_quit(s);
}

static void test_tc49_hsm_bounds(void)
{
    QTestState *s = tc49_hsm_test_init();
    uint32_t ports = 0xb0402000;
    const uint32_t bad[][2] = {
        { ports, 0 }, { ports, UINT32_MAX }, { ports + 1, 2 },
        { 0xb08ffff0, 2 }, { 0xfffffffc, 2 },
    };

    for (unsigned n = 0; n < ARRAY_SIZE(bad); n++) {
        /* Reconfiguration must also invalidate an earlier valid pointer. */
        tc49_hsm_config(s, 0, ports, 2);
        tc49_hsm_config(s, 0, bad[n][0], bad[n][1]);
        qtest_writel(s, ports, 0xabcdef01);
        tc49_hsm_request(s, 0, 1u << 25, 0);
        g_assert_cmphex(qtest_readl(s, ports), ==, 0xabcdef01);
    }
    tc49_hsm_config(s, 0, ports, 2);
    tc49_hsm_request(s, 0, 1u << 25, UINT32_MAX);
    tc49_hsm_request(s, 0, 1u << 25, 2);
    g_assert_cmphex(qtest_readl(s, ports), ==, 0xabcdef01);
    qtest_quit(s);
}

static void test_tc49_hsm_slots(void)
{
    QTestState *s = tc49_hsm_test_init();

    tc49_hsm_config(s, 0, 0x90402000, 2); /* cached LMU alias */
    tc49_hsm_config(s, 9, 0xb0403000, 2);
    qtest_writel(s, 0xb0402000, 4);
    qtest_writel(s, 0xb0403000, 4);
    tc49_hsm_request(s, 9, 1u << 25, 0);
    g_assert_cmphex(qtest_readl(s, 0xb0402000), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0xb0403000), ==, 3);
    tc49_hsm_request(s, 0, 1u << 25, 0);
    g_assert_cmphex(qtest_readl(s, 0xb0402000), ==, 3);
    qtest_quit(s);
}

static void test_tc49_hsm_notification(void)
{
    QTestState *s = tc49_hsm_test_init();
    uint32_t old, flags;

    tc49_hsm_config(s, 0, 0xb0402000, 2);
    old = qtest_readl(s, 0x1003bf80);
    flags = old ^ (1u << 25) ^ (1u << 23);
    qtest_writel(s, 0xb0402000, 4);
    qtest_writel(s, 0xb0402010, 4);
    qtest_writel(s, 0x1003bd08, 0); /* old payload */
    /* The driver writes flags before the payload. */
    qtest_writel(s, 0x1003bd00, flags);
    qtest_clock_step(s, 400000);
    g_assert_cmphex(qtest_readl(s, 0x1003bf80), ==, old);
    g_assert_cmphex(qtest_readl(s, 0xb0402000), ==, 4);
    qtest_writel(s, 0x1003bd08, 1);
    qtest_writel(s, 0xf00308a0, 1u << 29);
    qtest_clock_step(s, 200000);
    g_assert_cmphex(qtest_readl(s, 0x1003bf80), ==, old ^ (1u << 25));
    g_assert_cmphex(qtest_readl(s, 0xb0402000), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0xb0402010), ==, 3);
    g_assert_cmphex(qtest_readl(s, 0xf00308a0) & (1u << 28), ==, 0);
    qtest_writel(s, 0xb0402010, 4);
    qtest_writel(s, 0xf00308a4, 1u << 29);
    qtest_clock_step(s, 200000);
    g_assert_cmphex(qtest_readl(s, 0x1003bf80), ==, flags);
    g_assert_cmphex(qtest_readl(s, 0xb0402010), ==, 3);
    qtest_quit(s);
}

static void test_tc49_hsm_doorbell_status(void)
{
    QTestState *s = tc49_hsm_test_init();

    /* The old HSM source indices accidentally addressed DMA0 CH92/93. */
    qtest_writel(s, 0xf00328a0, 1u << 26);
    qtest_writel(s, 0xf00328a4, 1u << 26);
    for (unsigned n = 0; n < 2; n++) {
        uint32_t swc = 0xf00308a0 + n * 4;
        uint32_t src = 0xf00334e0 + n * 4;

        qtest_writel(s, swc, 1u << 29);
        g_assert_cmphex(qtest_readl(s, swc), ==, 1u << 28);
        g_assert_cmphex(qtest_readl(s, src), ==, 1u << 24);
        qtest_writel(s, swc, 1u << 29);
        g_assert_cmphex(qtest_readl(s, swc), ==,
                        (1u << 28) | (1u << 30));
        qtest_writel(s, swc, 1u << 31);
        g_assert_cmphex(qtest_readl(s, swc), ==, 1u << 28);
        qtest_writel(s, src, 1u << 25);
        g_assert_cmphex(qtest_readl(s, swc), ==, 0);
    }
    qtest_clock_step(s, 400000);
    g_assert_cmphex(qtest_readl(s, 0xf00328a0) & (1u << 24), ==, 1u << 24);
    g_assert_cmphex(qtest_readl(s, 0xf00328a4) & (1u << 24), ==, 1u << 24);
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("tricore/tc49/hsm-completion", test_tc49_hsm_completion);
    qtest_add_func("tricore/tc49/hsm-bounds", test_tc49_hsm_bounds);
    qtest_add_func("tricore/tc49/hsm-slots", test_tc49_hsm_slots);
    qtest_add_func("tricore/tc49/hsm-notification", test_tc49_hsm_notification);
    qtest_add_func("tricore/tc49/hsm-doorbell-status",
                   test_tc49_hsm_doorbell_status);
    qtest_add_func("tricore/tc49/egtm-tbu-ch3", test_tc49_egtm_tbu_ch3);
    qtest_add_func("tricore/tc4z/dlmu-read-bounds", test_dlmu_read_bounds);
    qtest_add_func("tricore/tc4z/dlmu-read-shadow", test_dlmu_read_shadow);
    qtest_add_func("tricore/tc4z/dlmu-read-smu", test_dlmu_read_smu);
    qtest_add_func("tricore/tc4z/dlmu-read-kernel", test_dlmu_read_kernel);
    qtest_add_data_func("tricore/tc4z/dlmu-read-system-reset", GINT_TO_POINTER(0), test_dlmu_read_reset);
    qtest_add_data_func("tricore/tc4z/dlmu-read-application-reset", GINT_TO_POINTER(1), test_dlmu_read_reset);
    qtest_add_data_func("tricore/tc4z/dlmu-read-migration", GINT_TO_POINTER(0), test_dlmu_read_migration);
    qtest_add_data_func("tricore/tc4z/dlmu-read-legacy-migration", GINT_TO_POINTER(1), test_dlmu_read_migration);
    qtest_add_data_func("tricore/tc4z/dlmu-read-dma-allow", GINT_TO_POINTER(0), test_dlmu_read_dma);
    qtest_add_data_func("tricore/tc4z/dlmu-read-dma-deny", GINT_TO_POINTER(1), test_dlmu_read_dma);
    qtest_add_data_func("tricore/tc4z/dlmu-read-geth-allow", GINT_TO_POINTER(0), test_dlmu_read_geth);
    qtest_add_data_func("tricore/tc4z/dlmu-read-geth-tx-ring-deny", GINT_TO_POINTER(1), test_dlmu_read_geth);
    qtest_add_data_func("tricore/tc4z/dlmu-read-geth-tx-buffer-deny", GINT_TO_POINTER(2), test_dlmu_read_geth);
    qtest_add_data_func("tricore/tc4z/dlmu-read-geth-rx-ring-deny", GINT_TO_POINTER(3), test_dlmu_read_geth);
    qtest_add_func("tricore/tc4z/dlmu-read-basic", test_dlmu_read_basic);
    qtest_add_func("tricore/tc4z/dlmu-read-tags", test_dlmu_read_tags);
    qtest_add_func("tricore/tc4z/dlmu-read-attributes", test_dlmu_read_attributes);
    qtest_add_func("tricore/tc4z/dlmu-read-first-latch", test_dlmu_read_first_latch);
    qtest_add_func("tricore/tc4z/dspr-read-shadow", test_dspr_read_shadow);
    qtest_add_func("tricore/tc4z/dspr-read-smu", test_dspr_read_smu);
    qtest_add_func("tricore/tc4z/dspr-read-kernel", test_dspr_read_kernel);
    qtest_add_func("tricore/tc4z/dspr-read-debug-local", test_dspr_read_debug_local);
    qtest_add_func("tricore/tc4z/dspr-read-bank-end", test_dspr_read_bank_end);
    qtest_add_data_func("tricore/tc4z/dspr-read-system-reset", GINT_TO_POINTER(0), test_dspr_read_reset);
    qtest_add_data_func("tricore/tc4z/dspr-read-application-reset", GINT_TO_POINTER(1), test_dspr_read_reset);
    qtest_add_data_func("tricore/tc4z/dspr-read-migration", GINT_TO_POINTER(0), test_dspr_read_migration);
    qtest_add_data_func("tricore/tc4z/dspr-read-legacy-migration", GINT_TO_POINTER(1), test_dspr_read_migration);
    qtest_add_data_func("tricore/tc4z/dspr-read-dma-allow", GINT_TO_POINTER(0), test_dspr_read_dma);
    qtest_add_data_func("tricore/tc4z/dspr-read-dma-deny", GINT_TO_POINTER(1), test_dspr_read_dma);
    qtest_add_data_func("tricore/tc4z/dspr-read-geth-allow", GINT_TO_POINTER(0), test_dspr_read_geth);
    qtest_add_data_func("tricore/tc4z/dspr-read-geth-tx-ring-deny", GINT_TO_POINTER(1), test_dspr_read_geth);
    qtest_add_data_func("tricore/tc4z/dspr-read-geth-tx-buffer-deny", GINT_TO_POINTER(2), test_dspr_read_geth);
    qtest_add_data_func("tricore/tc4z/dspr-read-geth-rx-ring-deny", GINT_TO_POINTER(3), test_dspr_read_geth);
    qtest_add_func("tricore/tc4z/pspr-alias-isolation", test_pspr_alias_isolation);
    qtest_add_func("tricore/tc4z/pspr-alias-compat-width", test_pspr_alias_compat_width);
    qtest_add_func("tricore/tc4z/pspr-alias-kernel", test_pspr_alias_kernel);
    qtest_add_data_func("tricore/tc4z/pspr-alias-system-reset", GINT_TO_POINTER(0), test_pspr_alias_reset);
    qtest_add_data_func("tricore/tc4z/pspr-alias-application-reset", GINT_TO_POINTER(1), test_pspr_alias_reset);
    qtest_add_data_func("tricore/tc4z/pspr-alias-migration", GINT_TO_POINTER(0), test_pspr_alias_migration);
    qtest_add_data_func("tricore/tc4z/pspr-alias-legacy-migration", GINT_TO_POINTER(1), test_pspr_alias_migration);
    qtest_add_func("tricore/tc4z/pspr-alias-basic", test_pspr_alias_basic);
    qtest_add_func("tricore/tc4z/pspr-alias-toggle", test_pspr_alias_toggle);
    qtest_add_func("tricore/tc4z/pspr-alias-holes", test_pspr_alias_holes);
    qtest_add_func("tricore/tc4z/pspr-alias-local", test_pspr_alias_local);
    qtest_add_func("tricore/tc4z/dspr-read-basic", test_dspr_read_basic);
    qtest_add_func("tricore/tc4z/dspr-read-tags", test_dspr_read_tags);
    qtest_add_func("tricore/tc4z/dspr-read-attributes", test_dspr_read_attributes);
    qtest_add_func("tricore/tc4z/dspr-read-first-latch", test_dspr_read_first_latch);
    qtest_add_func("tricore/tc4z/dspr-read-bounds", test_dspr_read_bounds);
    qtest_add_func("tricore/tc4z/dspr-read-bit29", test_dspr_read_bit29);
    qtest_add_func("tricore/tc4z/cpu-integrity-first-latch", test_cpu_integrity_first_latch);
    qtest_add_func("tricore/tc4z/cpu-integrity-master-attributes", test_cpu_integrity_master_attributes);
    qtest_add_func("tricore/tc4z/cpu-integrity-prot-targets", test_cpu_integrity_prot_targets);
    qtest_add_func("tricore/tc4z/cpu-integrity-kernel-clear", test_cpu_integrity_kernel_clear);
    qtest_add_func("tricore/tc4z/cpu-integrity-qualification", test_cpu_integrity_qualification);
    qtest_add_func("tricore/tc4z/cpu-integrity-stm", test_cpu_integrity_stm);
    qtest_add_func("tricore/tc4z/cpu-integrity-smu", test_cpu_integrity_smu);
    qtest_add_data_func("tricore/tc4z/cpu-integrity-system-reset", GINT_TO_POINTER(0), test_cpu_integrity_system_reset);
    qtest_add_data_func("tricore/tc4z/cpu-integrity-application-reset", GINT_TO_POINTER(1), test_cpu_integrity_system_reset);
    qtest_add_data_func("tricore/tc4z/cpu-integrity-migration", GINT_TO_POINTER(0), test_cpu_integrity_migration);
    qtest_add_data_func("tricore/tc4z/cpu-integrity-legacy-migration", GINT_TO_POINTER(1), test_cpu_integrity_migration);
    qtest_add_func("tricore/tc4z/dma-time-ocds-retention", test_dma_time_ocds_retention);
    qtest_add_func("tricore/tc4z/dma-time-ocds-suspend", test_dma_time_ocds_suspend);
    qtest_add_func("tricore/tc4z/dma-time-ocds-migration", test_dma_time_ocds_migration);
    qtest_add_func("tricore/tc4z/dma-time-ocds-legacy-migration", test_dma_time_ocds_legacy_migration);
    qtest_add_func("tricore/tc4z/geth-mdio-registers", test_geth_mdio_registers);
    qtest_add_func("tricore/tc4z/geth-mdio-wire", test_geth_mdio_wire);
    qtest_add_func("tricore/tc4z/geth-mdio-clock-reset", test_geth_mdio_clock_reset);
    qtest_add_func("tricore/tc4z/geth-mdio-irq", test_geth_mdio_irq);
    qtest_add_func("tricore/tc4z/geth-mdio-migration", test_geth_mdio_migration);
    qtest_add_func("tricore/tc4z/geth-mdio-legacy-migration", test_geth_mdio_legacy_migration);
    qtest_add_func("tricore/tc4z/can-node-buses", test_can_node_buses);
    qtest_add_func("tricore/tc4z/can-activity", test_can_activity);
    qtest_add_func("tricore/tc4z/memory", test_memory);
    qtest_add_func("tricore/tc4z/port-digital", test_port_digital);
    qtest_add_func("tricore/tc4z/port-levels", test_port_levels);
    qtest_add_func("tricore/tc4z/port-access", test_port_access);
    qtest_add_func("tricore/tc4z/port-reset-prot", test_port_reset_prot);
    qtest_add_func("tricore/tc4z/port-migration", test_port_migration);
    qtest_add_func("tricore/tc4z/port-legacy-migration", test_port_legacy_migration);
    qtest_add_func("tricore/tc4z/core-release-reset", test_core_release_reset);
    qtest_add_func("tricore/tc4z/cpu-kernel-reset", test_cpu_kernel_reset);
    qtest_add_func("tricore/tc4z/cpu-kernel-reset-migration", test_cpu_kernel_reset_migration);
    qtest_add_func("tricore/tc4z/cpu-prot-states", test_cpu_prot_states);
    qtest_add_func("tricore/tc4z/cpu-prot-reset", test_cpu_prot_reset);
    qtest_add_func("tricore/tc4z/cpu-prot-migration", test_cpu_prot_migration);
    qtest_add_func("tricore/tc4z/cpu-apu-states", test_cpu_apu_states);
    qtest_add_func("tricore/tc4z/cpu-apu-reset", test_cpu_apu_reset);
    qtest_add_func("tricore/tc4z/cpu-apu-migration", test_cpu_apu_migration);
    qtest_add_func("tricore/tc4z/dma-cpu-apu", test_dma_cpu_apu);
    qtest_add_func("tricore/tc4z/dma-protection", test_dma_protection);
    qtest_add_func("tricore/tc4z/dma-lcltest", test_dma_lcltest);
    qtest_add_func("tricore/tc4z/dma-lcltest-access", test_dma_lcltest_access);
    qtest_add_func("tricore/tc4z/dma-lcltest-migration", test_dma_lcltest_migration);
    qtest_add_func("tricore/tc4z/dma-protection-reset", test_dma_protection_reset);
    qtest_add_func("tricore/tc4z/dma-protection-migration", test_dma_protection_migration);
    qtest_add_func("tricore/tc4z/dma-rp-apu", test_dma_rp_apu);
    qtest_add_func("tricore/tc4z/dma-channel-assignment", test_dma_channel_assignment);
    qtest_add_func("tricore/tc4z/dma-clock-access", test_dma_clock_access);
    qtest_add_func("tricore/tc4z/dma-clock-access-migration", test_dma_clock_access_migration);
    qtest_add_func("tricore/tc4z/dma-access-width", test_dma_access_width);
    qtest_add_func("tricore/tc4z/dma-rp-apu-masters", test_dma_rp_apu_masters);
    qtest_add_func("tricore/tc4z/stm-protection", test_stm_protection);
    qtest_add_func("tricore/tc4z/stm-apu-reset", test_stm_apu_reset);
    qtest_add_func("tricore/tc4z/stm-apu-migration", test_stm_apu_migration);
    qtest_add_func("tricore/tc4z/dma-stm-apu", test_dma_stm_apu);
    qtest_add_func("tricore/tc4z/mpu-registers", test_mpu_registers);
    qtest_add_func("tricore/tc4z/tps-timers", test_tps_timers);
    qtest_add_func("tricore/tc4z/tps-clock", test_tps_clock);
    qtest_add_func("tricore/tc4z/tps-migration", test_tps_migration);
    qtest_add_func("tricore/tc4z/scu-trap-routing", test_scu_trap_routing);
    qtest_add_func("tricore/tc4z/scu-trap-migration", test_scu_trap_migration);
    qtest_add_func("tricore/tc4z/smu-config", test_smu_config);
    qtest_add_func("tricore/tc4z/smu-cpu-reset", test_smu_cpu_reset);
    qtest_add_func("tricore/tc4z/smu-cpu-reset-migration", test_smu_cpu_reset_migration);
    qtest_add_func("tricore/tc4z/smu-software-irq", test_smu_software_irq);
    qtest_add_func("tricore/tc4z/smu-watchdog-nmi", test_smu_watchdog_nmi);
    qtest_add_func("tricore/tc4z/smu-level-alarm", test_smu_level_alarm);
    qtest_add_func("tricore/tc4z/smu-counter", test_smu_counter);
    qtest_add_func("tricore/tc4z/smu-migration", test_smu_migration);
    qtest_add_func("tricore/tc4z/smu-recovery", test_smu_recovery);
    qtest_add_func("tricore/tc4z/smu-recovery-dividers", test_smu_recovery_dividers);
    qtest_add_func("tricore/tc4z/smu-recovery-clock", test_smu_recovery_clock);
    qtest_add_func("tricore/tc4z/smu-recovery-migration", test_smu_recovery_migration);
    qtest_add_func("tricore/tc4z/wtu-access", test_wtu_access);
    qtest_add_func("tricore/tc4z/wtu-subword", test_wtu_subword);
    qtest_add_func("tricore/tc4z/wtu-password-window", test_wtu_password_window);
    qtest_add_func("tricore/tc4z/wtu-timers", test_wtu_timers);
    qtest_add_func("tricore/tc4z/wtu-alarm-restriction", test_wtu_alarm_restriction);
    qtest_add_func("tricore/tc4z/wtu-clock-wakeup", test_wtu_clock_wakeup);
    qtest_add_func("tricore/tc4z/wtu-migration", test_wtu_migration);
    qtest_add_func("tricore/tc4z/stm-divider", test_stm_divider);
    qtest_add_func("tricore/tc4z/stm-compare", test_stm_compare);
    qtest_add_func("tricore/tc4z/stm-counter-gating", test_stm_counter_gating);
    qtest_add_func("tricore/tc4z/stm-shifted-compare", test_stm_shifted_compare);
    qtest_add_func("tricore/tc4z/interrupt-routing", test_interrupt_routing);
    qtest_add_func("tricore/tc4z/interrupt-retrigger",
                   test_interrupt_retrigger);
    qtest_add_data_func("tricore/tc4z/interrupt-arbitration", "tc4z",
                        test_interrupt_arbitration);
    qtest_add_data_func("tricore/tc49/interrupt-arbitration", "tc49",
                        test_interrupt_arbitration);
    qtest_add_data_func("tricore/tc4z/interrupt-priority-migration", "tc4z",
                        test_interrupt_priority_migration);
    qtest_add_data_func("tricore/tc49/interrupt-priority-migration", "tc49",
                        test_interrupt_priority_migration);
    qtest_add_data_func("tricore/tc4z/interrupt-priority-legacy-migration", "legacy",
                        test_interrupt_priority_migration);
    qtest_add_func("tricore/tc4z/interrupt-partial-access",
                   test_interrupt_partial_access);
    qtest_add_data_func("tricore/tc4z/interrupt-source-matrix", "tc4z",
                        test_interrupt_source_matrix);
    qtest_add_data_func("tricore/tc49/interrupt-source-matrix", "tc49",
                        test_interrupt_source_matrix);
    qtest_add_func("tricore/tc4z/hex-boot", test_hex_boot);
    qtest_add_func("tricore/tc4z/tc4dx-compatibility",
                   test_tc4dx_compatibility);
    qtest_add_data_func("tricore/tc4z/dre-config", "tc4z",
                        test_tc4x_dre_config);
    qtest_add_data_func("tricore/tc49/dre-config", "tc49",
                        test_tc4x_dre_config);
    qtest_add_func("tricore/tc4z/lmu-region-config", test_lmu_regions);
    qtest_add_func("tricore/tc4z/hsphy-control", test_hsphy_control);
    qtest_add_func("tricore/tc4z/hsphy-boot-phyreg", test_hsphy_boot_phyreg);
    qtest_add_func("tricore/tc4z/hsphy-xpcs", test_hsphy_xpcs);
    qtest_add_func("tricore/tc4z/smm-software-reset", test_smm_software_reset);
    qtest_add_func("tricore/tc4z/smm-application-reset", test_smm_application_reset);
    qtest_add_func("tricore/tc4z/smm-application-migration", test_smm_application_migration);
    qtest_add_func("tricore/tc4z/application-time-domains", test_application_time_domains);
    qtest_add_func("tricore/tc4z/application-time-migration", test_application_time_migration);
    qtest_add_func("tricore/tc4z/smm-stm-reset", test_smm_stm_reset);
    qtest_add_func("tricore/tc4z/stm-reset-groups", test_stm_reset_groups);
    qtest_add_func("tricore/tc4z/stm-reset-migration", test_stm_reset_migration);
    qtest_add_func("tricore/tc4z/smm-smu-reset", test_smm_smu_reset);
    qtest_add_func("tricore/tc4z/smm-smu-application-reset", test_smm_smu_application_reset);
    qtest_add_func("tricore/tc4z/smm-watchdog-application-reset", test_smm_watchdog_application_reset);
    qtest_add_func("tricore/tc4z/smm-held-smu-input-single-reset",
                   test_smm_held_smu_input_single_reset);
    qtest_add_func("tricore/tc4z/smm-double-reset-migration", test_smm_double_reset_migration);
    qtest_add_func("tricore/tc4z/smm-watchdog-reset", test_smm_watchdog_reset);
    qtest_add_func("tricore/tc4z/smm-smu-routing", test_smm_smu_routing);
    qtest_add_func("tricore/tc4z/smm-smu-migration", test_smm_smu_migration);
    qtest_add_func("tricore/tc4z/vmt-lmu-clear", test_vmt_lmu_clear);
    qtest_add_func("tricore/tc4z/dma-transfer", test_dma_transfer);
    qtest_add_func("tricore/tc4z/dma-requests", test_dma_requests);
    qtest_add_func("tricore/tc4z/dma-errors", test_dma_errors);
    qtest_add_func("tricore/tc4z/dma-bus-error-recovery", test_dma_bus_error_recovery);
    qtest_add_func("tricore/tc4z/dma-bus-error-widths", test_dma_bus_error_widths);
    qtest_add_func("tricore/tc4z/dma-bus-error-link", test_dma_bus_error_link);
    qtest_add_func("tricore/tc4z/dma-channel-reset", test_dma_channel_reset);
    qtest_add_func("tricore/tc4z/dma-error-events", test_dma_error_events);
    qtest_add_func("tricore/tc4z/dma-crc", test_dma_crc);
    qtest_add_func("tricore/tc4z/dma-linked-list", test_dma_linked_list);
    qtest_add_func("tricore/tc4z/dma-link-errors", test_dma_link_errors);
    qtest_add_func("tricore/tc4z/dma-link-control", test_dma_link_control);
    qtest_add_func("tricore/tc4z/dma-bus-moves", test_dma_bus_moves);
    qtest_add_func("tricore/tc4z/dma-ir-requests", test_dma_ir_requests);
    qtest_add_func("tricore/tc4z/dma-shadow", test_dma_shadow);
    qtest_add_func("tricore/tc4z/dma-daisy-chain", test_dma_daisy_chain);
    qtest_add_func("tricore/tc4z/dma-pattern", test_dma_pattern);
    qtest_add_func("tricore/tc4z/dma-time", test_dma_time);
    qtest_add_func("tricore/tc4z/dma-wrap-interrupt", test_dma_wrap_interrupt);
    qtest_add_func("tricore/tc4z/dma-double-buffer", test_dma_double_buffer);
    qtest_add_func("tricore/tc4z/dma-conditional-list", test_dma_conditional_list);
    qtest_add_func("tricore/tc4z/dma-arbitration", test_dma_arbitration);
    qtest_add_func("tricore/tc4z/dma-conditional-chain", test_dma_conditional_chain);
    qtest_add_func("tricore/tc4z/dma-double-buffer-migration", test_dma_double_buffer_migration);
    qtest_add_func("tricore/tc4z/dma-double-buffer-software", test_dma_double_buffer_software);
    qtest_add_func("tricore/tc4z/dma-link-wrap", test_dma_link_wrap);
    qtest_add_func("tricore/tc4z/dma-timestamp", test_dma_timestamp);
    qtest_add_func("tricore/tc4z/dma-pattern-edges", test_dma_pattern_edges);
    qtest_add_func("tricore/tc4z/dma-interrupt-control", test_dma_interrupt_control);
    qtest_add_func("tricore/tc4z/qspi-dma-receive", test_qspi_dma_receive);
    qtest_add_func("tricore/tc4z/qspi-event-requests", test_qspi_event_requests);
    qtest_add_func("tricore/tc4z/qspi-request-mask", test_qspi_request_mask);
    qtest_add_func("tricore/tc4z/qspi-request-drain", test_qspi_request_drain);
    qtest_add_func("tricore/tc4z/qspi-request-dma", test_qspi_request_dma);
    qtest_add_func("tricore/tc4z/qspi-request-migration", test_qspi_request_migration);
    qtest_add_func("tricore/tc4z/qspi-dma-reenable", test_qspi_dma_reenable);
    qtest_add_data_func("tricore/tc4z/qspi-dma-duplex", GINT_TO_POINTER(0),
                       test_qspi_dma_duplex);
    qtest_add_data_func("tricore/tc4z/qspi-move-counter-dma", GINT_TO_POINTER(1),
                       test_qspi_dma_duplex);
    qtest_add_func("tricore/tc4z/qspi-long-frames", test_qspi_long_frames);
    qtest_add_func("tricore/tc4z/qspi-mix-frames", test_qspi_mix_frames);
    qtest_add_func("tricore/tc4z/qspi-move-counter-interrupt", test_qspi_move_counter_interrupt);
    qtest_add_func("tricore/tc4z/qspi-move-counter", test_qspi_move_counter);
    qtest_add_func("tricore/tc4z/qspi-hardware-trigger", test_qspi_hardware_trigger);
    qtest_add_func("tricore/tc4z/qspi-egtm-trigger", test_qspi_egtm_trigger);
    qtest_add_func("tricore/tc4z/qspi-egtm-migration", test_qspi_egtm_migration);
    qtest_add_func("tricore/tc4z/qspi-mix-fifo", test_qspi_mix_fifo);
    qtest_add_func("tricore/tc4z/qspi-mix-dma", test_qspi_mix_dma);
    qtest_add_func("tricore/tc4z/qspi-dma-xxl", test_qspi_dma_xxl);
    qtest_add_func("tricore/tc4z/qspi-external-flash", test_qspi_external_flash);
    qtest_add_func("tricore/tc4z/migration-pending-io", test_migration_pending_io);
    qtest_add_func("tricore/tc4z/qspi-control", test_qspi_control);
    qtest_add_func("tricore/tc4z/qspi-protection", test_qspi_protection);
    qtest_add_func("tricore/tc4z/qspi-dma-apu", test_qspi_dma_apu);
    qtest_add_func("tricore/tc4z/qspi-protection-migration", test_qspi_protection_migration);
    qtest_add_func("tricore/tc4z/qspi-debug-read", test_qspi_debug_read);
    qtest_add_func("tricore/tc4z/qspi-debug-read-migration", test_qspi_debug_read_migration);
    qtest_add_func("tricore/tc4z/qspi-expect", test_qspi_expect);
    qtest_add_func("tricore/tc4z/qspi-expect-migration", test_qspi_expect_migration);
    qtest_add_func("tricore/tc4z/qspi-stop-drain", test_qspi_stop_drain);
    qtest_add_func("tricore/tc4z/qspi-stop-drain-migration", test_qspi_stop_drain_migration);
    qtest_add_func("tricore/tc4z/qspi-clock-progress", test_qspi_clock_progress);
    qtest_add_func("tricore/tc4z/qspi-clock-progress-migration", test_qspi_clock_progress_migration);
    qtest_add_func("tricore/tc4z/qspi-clock-progress-legacy", test_qspi_clock_progress_legacy);
    qtest_add_func("tricore/tc4z/smm-reset-groups", test_smm_reset_groups);
    qtest_add_func("tricore/tc4z/smm-reset-group-migration", test_smm_reset_group_migration);
    qtest_add_func("tricore/tc4z/smm-reset-group-active", test_smm_reset_group_active);
    qtest_add_func("tricore/tc4z/qspi-kernel-reset", test_qspi_kernel_reset);
    qtest_add_func("tricore/tc4z/qspi-kernel-reset-migration", test_qspi_kernel_reset_migration);
    qtest_add_func("tricore/tc4z/qspi-loopback", test_qspi_loopback);
    qtest_add_func("tricore/tc4z/qspi-fifo-errors", test_qspi_fifo_errors);
    qtest_add_func("tricore/tc4z/qspi-fifo-irq-modes", test_qspi_fifo_irq_modes);
    qtest_add_func("tricore/tc4z/adc-control", test_adc_control);
    qtest_add_func("tricore/tc4z/tmadc-startup", test_tmadc_startup);
    qtest_add_func("tricore/tc4z/sent-control-time", test_sent_control_time);
    qtest_add_func("tricore/tc4z/sent-interrupt-watchdog",
                   test_sent_interrupt_watchdog);
    qtest_add_func("tricore/tc4z/egtm-access-config", test_egtm_access_config);
    qtest_add_func("tricore/tc4z/egtm-time-irq", test_egtm_time_irq);
    qtest_add_func("tricore/tc4z/egtm-tim-write-capture",
                   test_egtm_tim_write_capture);
    qtest_add_func("tricore/tc4z/egtm-groups-shadow", test_egtm_groups_shadow);
    qtest_add_func("tricore/tc4z/egtm-pwm", test_egtm_pwm);
    qtest_add_func("tricore/tc4z/egtm-irq-modes", test_egtm_irq_modes);
    qtest_add_func("tricore/tc4z/egtm-icm", test_egtm_icm);
    qtest_add_func("tricore/tc4z/nvmr-status", test_nvmr_status);
    qtest_add_func("tricore/tc4z/nvmr-eeprom-write", test_nvmr_eeprom_write);
    qtest_add_func("tricore/tc4z/nvmr-eeprom-errors", test_nvmr_eeprom_errors);
#ifndef _WIN32
    qtest_add_func("tricore/tc4z/nvmr-eeprom-persistence", test_nvmr_eeprom_persistence);
    qtest_add_func("tricore/tc4z/nvmr-file-migration", test_nvmr_file_migration);
    qtest_add_func("tricore/tc4z/nvmr-memdev-validation", test_nvmr_memdev_validation);
#endif
    qtest_add_func("tricore/tc4z/i2c-control", test_i2c_control);
    qtest_add_func("tricore/tc4z/i2c-request-clear", test_i2c_request_clear);
    qtest_add_func("tricore/tc4z/i2c-repeated-start-retarget",
                   test_i2c_repeated_start_retarget);
    qtest_add_func("tricore/tc4z/i2c-protection", test_i2c_protection);
    qtest_add_func("tricore/tc4z/i2c-dma-apu", test_i2c_dma_apu);
    qtest_add_func("tricore/tc4z/i2c-protection-migration", test_i2c_protection_migration);
    qtest_add_func("tricore/tc4z/i2c-kernel-reset", test_i2c_kernel_reset);
    qtest_add_func("tricore/tc4z/i2c-reset-group-active", test_i2c_reset_group_active);
    qtest_add_func("tricore/tc4z/i2c-reset-migration", test_i2c_reset_migration);
    qtest_add_func("tricore/tc4z/geth-control", test_geth_control);
    qtest_add_func("tricore/tc4z/geth-kernel-reset", test_geth_kernel_reset);
    qtest_add_func("tricore/tc4z/geth-reset-migration", test_geth_reset_migration);
    qtest_add_func("tricore/tc4z/geth-loopback", test_geth_loopback);
    qtest_add_func("tricore/tc4z/geth-dma-errors", test_geth_dma_errors);
    qtest_add_func("tricore/tc4z/geth-checksum-irq", test_geth_checksum_irq);
    qtest_add_func("tricore/tc4z/geth-rx-prefetch", test_geth_rx_prefetch);
    qtest_add_func("tricore/tc4z/geth-rx-prefetch-recycle", test_geth_rx_prefetch_recycle);
    qtest_add_func("tricore/tc4z/geth-rx-fifo-retention", test_geth_rx_fifo_retention);
    qtest_add_func("tricore/tc4z/geth-rx-fifo-capacity", test_geth_rx_fifo_capacity);
    qtest_add_func("tricore/tc4z/geth-rx-fifo-wrap", test_geth_rx_fifo_wrap);
    qtest_add_func("tricore/tc4z/geth-rx-fifo-timestamp", test_geth_rx_fifo_timestamp);
    qtest_add_func("tricore/tc4z/geth-rx-fifo-gate-reset", test_geth_rx_fifo_gate_reset);
    qtest_add_func("tricore/tc4z/geth-rx-fifo-migration", test_geth_rx_fifo_migration);
    qtest_add_func("tricore/tc4z/geth-rx-fifo-rpf-resume", test_geth_rx_fifo_rpf_resume);
    qtest_add_func("tricore/tc4z/geth-dma-paused-deadline", test_geth_dma_paused_deadline);
    qtest_add_func("tricore/tc4z/geth-timestamp", test_geth_timestamp);
    qtest_add_func("tricore/tc4z/can-sfr-protection", test_can_sfr_protection);
    qtest_add_func("tricore/tc4z/can-sfr-dma-apu", test_can_sfr_dma_apu);
    qtest_add_func("tricore/tc4z/can-sfr-protection-migration", test_can_sfr_protection_migration);
    qtest_add_func("tricore/tc4z/can-protocol-status", test_can_protocol_status);
    qtest_add_func("tricore/tc4z/can-error-logging", test_can_error_logging);
    qtest_add_func("tricore/tc4z/can-protocol-status-migration", test_can_protocol_status_migration);
    qtest_add_func("tricore/tc4z/can-error-states", test_can_error_states);
    qtest_add_func("tricore/tc4z/can-error-states-migration", test_can_error_states_migration);
    qtest_add_func("tricore/tc4z/can-clock-stop", test_can_clock_stop);
    qtest_add_func("tricore/tc4z/can-clock-stop-migration", test_can_clock_stop_migration);
    qtest_add_func("tricore/tc4z/can-module-loopback", test_can_module_loopback);
    qtest_add_func("tricore/tc4z/can-lout-local", test_can_lout_local);
    qtest_add_func("tricore/tc4z/can-lout-mesh", test_can_lout_mesh);
    qtest_add_data_func("tricore/tc4z/can-lout-migration", GINT_TO_POINTER(0),
                       test_can_lout_migration);
    qtest_add_data_func("tricore/tc4z/can-lout-legacy-migration", GINT_TO_POINTER(1),
                       test_can_lout_migration);
    qtest_add_func("tricore/tc4z/can-module-loopback-migration", test_can_module_loopback_migration);
#ifndef _WIN32
    qtest_add_func("tricore/tc4z/can-module-loopback-stream", test_can_module_loopback_stream);
#endif
    qtest_add_func("tricore/tc4z/can-control", test_can_control);
    qtest_add_func("tricore/tc4z/can-timestamp", test_can_timestamp);
    qtest_add_func("tricore/tc4z/can-timeout", test_can_timeout);
    qtest_add_func("tricore/tc4z/can-frame-timestamp", test_can_frame_timestamp);
    qtest_add_func("tricore/tc4z/can-counter-migration", test_can_counter_migration);
    qtest_add_func("tricore/tc4z/can-external-timestamp", test_can_external_timestamp);
    qtest_add_func("tricore/tc4z/can-timestamp-trigger", test_can_timestamp_trigger);
    qtest_add_func("tricore/tc4z/can-external-migration", test_can_external_migration);
    qtest_add_func("tricore/tc4z/can-egtm-trigger", test_can_egtm_trigger);
    qtest_add_func("tricore/tc4z/can-egtm-migration", test_can_egtm_migration);
    qtest_add_func("tricore/tc4z/can-tsu-timebase", test_can_tsu_timebase);
    qtest_add_func("tricore/tc4z/can-tsu-capture", test_can_tsu_capture);
    qtest_add_func("tricore/tc4z/can-tsu-overwrite", test_can_tsu_overwrite);
    qtest_add_func("tricore/tc4z/can-tsu-bus", test_can_tsu_bus);
    qtest_add_func("tricore/tc4z/can-tsu-migration", test_can_tsu_migration);
    qtest_add_func("tricore/tc4z/can-timed-tx", test_can_timed_tx);
    qtest_add_func("tricore/tc4z/can-tx-trigger-input", test_can_tx_trigger_input);
    qtest_add_func("tricore/tc4z/can-egtm-tx", test_can_egtm_tx);
    qtest_add_func("tricore/tc4z/can-tx-trigger-migration", test_can_tx_trigger_migration);
    qtest_add_func("tricore/tc4z/can-rx-timeout", test_can_rx_timeout);
    qtest_add_func("tricore/tc4z/can-rx-timeout-receive", test_can_rx_timeout_receive);
    qtest_add_func("tricore/tc4z/can-rx-timeout-trigger", test_can_rx_timeout_trigger);
    qtest_add_func("tricore/tc4z/can-rx-timeout-migration", test_can_rx_timeout_migration);
    qtest_add_func("tricore/tc4z/can-loopback", test_can_loopback);
    qtest_add_func("tricore/tc4z/can-bus-irq", test_can_bus_irq);
    qtest_add_func("tricore/tc4z/can-filters-overflow", test_can_filters_overflow);
    qtest_add_func("tricore/tc4z/can-node-contract-matrix",
                   test_can_node_contract_matrix);
    qtest_add_func("tricore/tc4z/can-shared-interrupt", test_can_shared_interrupt);
    qtest_add_func("tricore/tc4z/can-errors", test_can_errors);
    qtest_add_func("tricore/tc4z/can-tx-order", test_can_tx_order);
#ifndef _WIN32
    qtest_add_func("tricore/tc4z/geth-socket", test_geth_socket);
    qtest_add_func("tricore/tc4z/can-stream", test_can_stream);
    qtest_add_func("tricore/tc4z/can-stream-invalid", test_can_stream_invalid);
#endif
    qtest_add_func("tricore/tc4z/i2c-expander", test_i2c_expander);
    qtest_add_func("tricore/tc4z/i2c-fifo-irq-clock", test_i2c_fifo_irq_clock);
    qtest_add_func("tricore/tc4z/audio-pll", test_audio_pll);
    qtest_add_func("tricore/tc4z/ramp-clock", test_ramp_clock);
    qtest_add_func("tricore/tc4z/dma-disable-drain", test_dma_disable_drain);
    qtest_add_func("tricore/tc4z/dma-disable-cancel", test_dma_disable_cancel);
    qtest_add_func("tricore/tc4z/dma-disable-ir", test_dma_disable_ir);
    qtest_add_func("tricore/tc4z/dma-disable-errors-links", test_dma_disable_errors_links);
    qtest_add_func("tricore/tc4z/dma-disable-clock", test_dma_disable_clock);
    qtest_add_func("tricore/tc4z/dma-inflight-halt-reset", test_dma_inflight_halt_reset);
    qtest_add_data_func("tricore/tc4z/dma-disable-migration", GINT_TO_POINTER(0),
                       test_dma_disable_migration);
    qtest_add_data_func("tricore/tc4z/dma-disable-legacy-migration", GINT_TO_POINTER(1),
                       test_dma_disable_migration);
    qtest_add_func("tricore/tc4z/smm-access-protection", test_smm_access_protection);
    qtest_add_func("tricore/tc4z/smm-prot-owner-widths", test_smm_prot_owner_widths);
    qtest_add_func("tricore/tc4z/smm-cs-protection", test_smm_cs_protection);
    qtest_add_func("tricore/tc4z/smm-dma-apu", test_smm_dma_apu);
    qtest_add_func("tricore/tc4z/smm-vm-prs-protection", test_smm_vm_prs_protection);
    qtest_add_data_func("tricore/tc4z/smm-protection-migration", GINT_TO_POINTER(0),
                       test_smm_protection_migration);
    qtest_add_data_func("tricore/tc4z/smm-protection-legacy-migration", GINT_TO_POINTER(1),
                       test_smm_protection_migration);
    qtest_add_func("tricore/tc4z/dma-power-access", test_dma_power_access);
    qtest_add_func("tricore/tc4z/dma-power-drain", test_dma_power_drain);
    qtest_add_func("tricore/tc4z/dma-power-edis", test_dma_power_edis);
    qtest_add_func("tricore/tc4z/dma-power-cancel", test_dma_power_cancel);
    qtest_add_func("tricore/tc4z/dma-power-ir", test_dma_power_ir);
    qtest_add_data_func("tricore/tc4z/dma-power-migration", GINT_TO_POINTER(0),
                       test_dma_power_migration);
    qtest_add_data_func("tricore/tc4z/dma-power-asleep-migration", GINT_TO_POINTER(1),
                       test_dma_power_migration);
    qtest_add_data_func("tricore/tc4z/dma-power-legacy-migration", GINT_TO_POINTER(2),
                       test_dma_power_migration);
    qtest_add_func("tricore/tc4z/clock-access-protection", test_clock_access_protection);
    qtest_add_func("tricore/tc4z/clock-prot-owner-widths", test_clock_prot_owner_widths);
    qtest_add_func("tricore/tc4z/clock-apu-vm-prs", test_clock_apu_vm_prs);
    qtest_add_func("tricore/tc4z/clock-frequency-protection", test_clock_frequency_protection);
    qtest_add_func("tricore/tc4z/clock-dma-apu", test_clock_dma_apu);
    qtest_add_func("tricore/tc4z/clock-protection-reset", test_clock_protection_reset);
    qtest_add_data_func("tricore/tc4z/clock-protection-migration", GINT_TO_POINTER(0),
                       test_clock_protection_migration);
    qtest_add_data_func("tricore/tc4z/clock-protection-legacy-migration", GINT_TO_POINTER(1),
                       test_clock_protection_migration);
    qtest_add_func("tricore/tc4z/dma-suspend-boundary", test_dma_suspend_boundary);
    qtest_add_func("tricore/tc4z/dma-suspend-selective", test_dma_suspend_selective);
    qtest_add_func("tricore/tc4z/dma-suspend-edit", test_dma_suspend_edit);
    qtest_add_func("tricore/tc4z/dma-suspend-cancel", test_dma_suspend_cancel);
    qtest_add_func("tricore/tc4z/dma-suspend-application-reset", test_dma_suspend_application_reset);
    qtest_add_func("tricore/tc4z/dma-suspend-controls", test_dma_suspend_controls);
    qtest_add_data_func("tricore/tc4z/dma-suspend-migration", GINT_TO_POINTER(0),
                       test_dma_suspend_migration);
    qtest_add_data_func("tricore/tc4z/dma-suspend-paused-migration", GINT_TO_POINTER(1),
                       test_dma_suspend_migration);
    qtest_add_data_func("tricore/tc4z/dma-suspend-legacy-migration", GINT_TO_POINTER(2),
                       test_dma_suspend_migration);
    qtest_add_func("tricore/tc4z/dma-clock-progress-gate", test_dma_clock_progress_gate);
    qtest_add_func("tricore/tc4z/dma-clock-progress-rate", test_dma_clock_progress_rate);
    qtest_add_func("tricore/tc4z/dma-clock-progress-engines", test_dma_clock_progress_engines);
    qtest_add_func("tricore/tc4z/dma-clock-progress-control", test_dma_clock_progress_control);
    qtest_add_data_func("tricore/tc4z/dma-clock-progress-migration", GINT_TO_POINTER(0),
                       test_dma_clock_progress_migration);
    qtest_add_data_func("tricore/tc4z/dma-clock-progress-gated-migration", GINT_TO_POINTER(1),
                       test_dma_clock_progress_migration);
    qtest_add_data_func("tricore/tc4z/dma-clock-progress-rate-migration", GINT_TO_POINTER(2),
                       test_dma_clock_progress_migration);
    qtest_add_data_func("tricore/tc4z/dma-clock-progress-legacy-migration", GINT_TO_POINTER(3),
                       test_dma_clock_progress_migration);
    qtest_add_data_func("tricore/tc4z/dma-clock-progress-legacy-gated-migration", GINT_TO_POINTER(4),
                       test_dma_clock_progress_migration);
    qtest_add_func("tricore/tc4z/dma-me-debug-access", test_dma_me_debug_access);
    qtest_add_func("tricore/tc4z/dma-me-debug-views", test_dma_me_debug_views);
    qtest_add_func("tricore/tc4z/dma-me-debug-dual", test_dma_me_debug_dual);
    qtest_add_func("tricore/tc4z/dma-me-debug-self-read", test_dma_me_debug_self_read);
    qtest_add_func("tricore/tc4z/dma-me-debug-buffer", test_dma_me_debug_buffer);
    qtest_add_func("tricore/tc4z/dma-me-debug-reset", test_dma_me_debug_reset);
    qtest_add_data_func("tricore/tc4z/dma-me-debug-migration", GINT_TO_POINTER(0), test_dma_me_debug_migration);
    qtest_add_data_func("tricore/tc4z/dma-me-debug-idle-migration", GINT_TO_POINTER(1), test_dma_me_debug_migration);
    qtest_add_data_func("tricore/tc4z/dma-me-debug-disabled-migration", GINT_TO_POINTER(2), test_dma_me_debug_migration);
    qtest_add_data_func("tricore/tc4z/dma-me-debug-legacy-migration", GINT_TO_POINTER(3), test_dma_me_debug_migration);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-application-off", GINT_TO_POINTER(0), test_dma_debug_reset_domains);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-system-off", GINT_TO_POINTER(1), test_dma_debug_reset_domains);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-application-on", GINT_TO_POINTER(2), test_dma_debug_reset_domains);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-system-on", GINT_TO_POINTER(3), test_dma_debug_reset_domains);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-cold", GINT_TO_POINTER(4), test_dma_debug_reset_domains);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-active", GINT_TO_POINTER(5), test_dma_debug_reset_domains);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-gated", GINT_TO_POINTER(6), test_dma_debug_reset_domains);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-disabled", GINT_TO_POINTER(7), test_dma_debug_reset_domains);
    qtest_add_func("tricore/tc4z/dma-debug-reset-enable-transition", test_dma_debug_reset_enable_transition);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-migration", GINT_TO_POINTER(0), test_dma_debug_reset_migration);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-off-migration", GINT_TO_POINTER(1), test_dma_debug_reset_migration);
    qtest_add_data_func("tricore/tc4z/dma-debug-reset-legacy-migration", GINT_TO_POINTER(2), test_dma_debug_reset_migration);
    qtest_add_func("tricore/tc4z/can-ram-apu-access", test_can_ram_apu_access);
    qtest_add_func("tricore/tc4z/can-ram-apu-boundaries", test_can_ram_apu_boundaries);
    qtest_add_func("tricore/tc4z/can-ram-apu-vm-prs", test_can_ram_apu_vm_prs);
    qtest_add_func("tricore/tc4z/can-ram-apu-overlap", test_can_ram_apu_overlap);
    qtest_add_func("tricore/tc4z/can-ram-apu-dma", test_can_ram_apu_dma);
    qtest_add_func("tricore/tc4z/can-ram-apu-internal", test_can_ram_apu_internal);
    qtest_add_data_func("tricore/tc4z/can-ram-apu-migration", GINT_TO_POINTER(0), test_can_ram_apu_migration);
    qtest_add_data_func("tricore/tc4z/can-ram-apu-legacy-migration", GINT_TO_POINTER(1), test_can_ram_apu_migration);
    qtest_add_func("tricore/tc4z/can-ram-apu-wide", test_can_ram_apu_wide);
    qtest_add_func("tricore/tc4z/lmu-protection", test_lmu_protection);
    qtest_add_func("tricore/tc4z/lmu-access-width", test_lmu_access_width);
    qtest_add_func("tricore/tc4z/lmu-shadow", test_lmu_shadow);
    qtest_add_func("tricore/tc4z/lmu-owner", test_lmu_owner);
    qtest_add_func("tricore/tc4z/lmu-secure-shadow", test_lmu_secure_shadow);
    qtest_add_func("tricore/tc4z/lmu-apu-alarm", test_lmu_apu_alarm);
    qtest_add_data_func("tricore/tc4z/lmu-config-migration", GINT_TO_POINTER(0), test_lmu_config_migration);
    qtest_add_data_func("tricore/tc4z/lmu-config-legacy-migration", GINT_TO_POINTER(1), test_lmu_config_migration);
    qtest_add_func("tricore/tc4z/peripheral-protinit-basic", test_peripheral_protinit_basic);
    qtest_add_func("tricore/tc4z/peripheral-protinit-states", test_peripheral_protinit_states);
    qtest_add_func("tricore/tc4z/peripheral-protinit-shadow", test_peripheral_protinit_shadow);
    qtest_add_func("tricore/tc4z/peripheral-protinit-reset", test_peripheral_protinit_reset);
    qtest_add_data_func("tricore/tc4z/peripheral-protinit-migration", GINT_TO_POINTER(0), test_peripheral_protinit_migration);
    qtest_add_data_func("tricore/tc4z/peripheral-protinit-legacy-migration", GINT_TO_POINTER(1), test_peripheral_protinit_migration);
    qtest_add_func("tricore/tc4z/stm-ocds-disabled", test_stm_ocds_disabled);
    qtest_add_func("tricore/tc4z/stm-ocds-modes", test_stm_ocds_modes);
    qtest_add_func("tricore/tc4z/stm-ocds-enable-gate", test_stm_ocds_enable_gate);
    qtest_add_func("tricore/tc4z/stm-ocds-six-cores", test_stm_ocds_six_cores);
    qtest_add_func("tricore/tc4z/stm-ocds-counter-write", test_stm_ocds_counter_write);
    qtest_add_func("tricore/tc4z/stm-ocds-compare", test_stm_ocds_compare);
    qtest_add_func("tricore/tc4z/stm-ocds-clc-phase", test_stm_ocds_clc_phase);
    qtest_add_func("tricore/tc4z/stm-ocds-clock-gating", test_stm_ocds_clock_gating);
    qtest_add_func("tricore/tc4z/stm-ocds-kernel-reset", test_stm_ocds_kernel_reset);
    qtest_add_func("tricore/tc4z/stm-ocds-reset-source", test_stm_ocds_reset_source);
    qtest_add_data_func("tricore/tc4z/stm-ocds-reset-system", GUINT_TO_POINTER(0), test_stm_ocds_reset);
    qtest_add_data_func("tricore/tc4z/stm-ocds-reset-app", GUINT_TO_POINTER(1), test_stm_ocds_reset);
    qtest_add_data_func("tricore/tc4z/stm-ocds-reset-system-keep", GUINT_TO_POINTER(2), test_stm_ocds_reset);
    qtest_add_data_func("tricore/tc4z/stm-ocds-reset-app-keep", GUINT_TO_POINTER(3), test_stm_ocds_reset);
    qtest_add_data_func("tricore/tc4z/stm-ocds-migration-running", GUINT_TO_POINTER(0), test_stm_ocds_migration);
    qtest_add_data_func("tricore/tc4z/stm-ocds-migration-paused", GUINT_TO_POINTER(1), test_stm_ocds_migration);
    qtest_add_data_func("tricore/tc4z/stm-ocds-migration-clc", GUINT_TO_POINTER(2), test_stm_ocds_migration);
    qtest_add_data_func("tricore/tc4z/stm-ocds-legacy-running", GUINT_TO_POINTER(3), test_stm_ocds_migration);
    qtest_add_data_func("tricore/tc4z/stm-ocds-legacy-clc", GUINT_TO_POINTER(4), test_stm_ocds_migration);
    qtest_add_func("tricore/tc4z/lmu-sram-basic", test_lmu_sram_basic);
    qtest_add_func("tricore/tc4z/lmu-sram-tags", test_lmu_sram_tags);
    qtest_add_func("tricore/tc4z/lmu-sram-overlap", test_lmu_sram_overlap);
    qtest_add_func("tricore/tc4z/lmu-sram-width", test_lmu_sram_width);
    qtest_add_func("tricore/tc4z/lmu-sram-attributes", test_lmu_sram_attributes);
    qtest_add_func("tricore/tc4z/lmu-sram-debug", test_lmu_sram_debug);
    qtest_add_func("tricore/tc4z/lmu-sram-vmt", test_lmu_sram_vmt);
    qtest_add_data_func("tricore/tc4z/lmu-sram-migration", GINT_TO_POINTER(0), test_lmu_sram_migration);
    qtest_add_data_func("tricore/tc4z/lmu-sram-legacy-migration", GINT_TO_POINTER(1), test_lmu_sram_migration);
    qtest_add_data_func("tricore/tc4z/lmu-sram-geth-0", GINT_TO_POINTER(0), test_lmu_sram_geth);
    qtest_add_data_func("tricore/tc4z/lmu-sram-geth-1", GINT_TO_POINTER(1), test_lmu_sram_geth);
    qtest_add_data_func("tricore/tc4z/lmu-sram-geth-2", GINT_TO_POINTER(2), test_lmu_sram_geth);
    qtest_add_data_func("tricore/tc4z/lmu-sram-geth-3", GINT_TO_POINTER(3), test_lmu_sram_geth);
    qtest_add_data_func("tricore/tc4z/lmu-sram-geth-5", GINT_TO_POINTER(5), test_lmu_sram_geth);
    qtest_add_data_func("tricore/tc4z/lmu-sram-geth-7", GINT_TO_POINTER(7), test_lmu_sram_geth);
    qtest_add_data_func("tricore/tc4z/lmu-sram-geth-8", GINT_TO_POINTER(8), test_lmu_sram_geth);
    qtest_add_data_func("tricore/tc4z/lmu-sram-dma-0", GINT_TO_POINTER(0), test_lmu_sram_dma);
    qtest_add_data_func("tricore/tc4z/lmu-sram-dma-1", GINT_TO_POINTER(1), test_lmu_sram_dma);
    qtest_add_data_func("tricore/tc4z/lmu-sram-dma-2", GINT_TO_POINTER(2), test_lmu_sram_dma);
    qtest_add_func("tricore/tc4z/cpu-memory-config-reset", test_cpu_memory_config_reset);
    qtest_add_func("tricore/tc4z/cpu-memory-config-regions", test_cpu_memory_config_regions);
    qtest_add_func("tricore/tc4z/cpu-memory-config-shadow", test_cpu_memory_config_shadow);
    qtest_add_func("tricore/tc4z/cpu-memory-config-secure", test_cpu_memory_config_secure);
    qtest_add_func("tricore/tc4z/cpu-memory-config-owner", test_cpu_memory_config_owner);
    qtest_add_func("tricore/tc4z/cpu-memory-config-width", test_cpu_memory_config_width);
    qtest_add_func("tricore/tc4z/cpu-memory-config-initdone", test_cpu_memory_config_initdone);
    qtest_add_func("tricore/tc4z/cpu-memory-config-kernel", test_cpu_memory_config_kernel);
    qtest_add_data_func("tricore/tc4z/cpu-memory-config-migration", GINT_TO_POINTER(0), test_cpu_memory_config_migration);
    qtest_add_data_func("tricore/tc4z/cpu-memory-config-legacy-migration", GINT_TO_POINTER(1), test_cpu_memory_config_migration);
    qtest_add_func("tricore/tc4z/cbs-no-tool", test_cbs_no_tool);
    return g_test_run();
}
