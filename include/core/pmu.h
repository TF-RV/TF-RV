/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

#ifndef CORE_PMU_H
#define CORE_PMU_H

/*
 * Performance monitoring: the machine counters (mcycle, minstret,
 * mhpmcounter3-31) handed out to S-mode, and firmware counters that count
 * what the firmware does on S-mode's behalf. Semantics and error codes are
 * those of the SBI PMU extension.
 *
 * Counter indices: 0-31 are the hardware counters, by CSR offset (1, the
 * place of 'time', is not a counter); PMU_FW_FIRST and up the firmware ones.
 */

#include <stdbool.h>
#include <stdint.h>

#define PMU_HW_COUNTERS 32
#define PMU_FW_COUNTERS 16
#define PMU_FW_FIRST PMU_HW_COUNTERS
#define PMU_COUNTERS (PMU_HW_COUNTERS + PMU_FW_COUNTERS)

#ifdef CONFIG_SBI_PMU

/* Boot hart, once: probe the counters, read the "riscv,pmu" node if any. */
void pmu_init(const void *fdt);
/* Every hart, before it enters the next stage: all counters released. */
void pmu_hart_init(void);
/* The calling hart changes domain, see <core/hart.h>. */
void pmu_hart_switch_out(void);
void pmu_hart_switch_in(bool fresh);

/* Count one occurrence of firmware event SBI_PMU_FW_* on the calling hart. */
void pmu_fw_event(unsigned int event);

long pmu_counter_info(unsigned long idx, unsigned long *info);
long pmu_counter_config(unsigned long base, unsigned long mask,
			unsigned long flags, unsigned long event_idx,
			uint64_t event_data, unsigned long *idx);
long pmu_counter_start(unsigned long base, unsigned long mask,
		       unsigned long flags, uint64_t value);
long pmu_counter_stop(unsigned long base, unsigned long mask,
		      unsigned long flags);
long pmu_counter_fw_read(unsigned long idx, uint64_t *value);
long pmu_snapshot_set_shmem(unsigned long lo, unsigned long hi,
			    unsigned long flags);

/* Counter overflow delivered as the SSE PMU overflow event (needs Sscofpmf). */
bool pmu_sse_supported(void);
void pmu_sse_enable(bool enable);
bool pmu_sse_overflow_irq(void);
void pmu_sse_complete(void);

/* A hardware counter's value, for emulation; false if it does not exist. */
bool pmu_hw_counter_get(unsigned int n, uint64_t *val);

/* Fill in the 'supported' bit of 'count' event entries at physical 'addr'. */
long pmu_event_info(unsigned long addr, unsigned long count);

#else

static inline void pmu_init(const void *fdt)
{
}

static inline void pmu_hart_init(void)
{
}

static inline void pmu_hart_switch_out(void)
{
}

static inline void pmu_hart_switch_in(bool fresh)
{
}

static inline void pmu_fw_event(unsigned int event)
{
}

static inline bool pmu_hw_counter_get(unsigned int n, uint64_t *val)
{
	return false;
}

static inline bool pmu_sse_supported(void)
{
	return false;
}

static inline void pmu_sse_enable(bool enable)
{
}

static inline bool pmu_sse_overflow_irq(void)
{
	return false;
}

static inline void pmu_sse_complete(void)
{
}

#endif

#endif
