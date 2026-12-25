#ifndef TC4X_TASK_MMIO_DIAG_H
#define TC4X_TASK_MMIO_DIAG_H
#include "qemu/typedefs.h"
/* Isolated optional observer callbacks, installed before vCPU threads start. */
extern bool (*tc4x_task_mmio_begin_cb)(CPUState *cpu, uint64_t addr, bool write);
extern void (*tc4x_task_mmio_end_cb)(CPUState *cpu, uint64_t addr, bool write);
extern void (*tc4x_task_mmio_locked_cb)(CPUState *cpu, bool lockless);
#endif
