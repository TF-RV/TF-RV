// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/*
 * RISC-V ACLINT MTIMER ("riscv,aclint-mtimer") and the timer half of the
 * SiFive CLINT ("riscv,clint0", "sifive,clint0"): one MTIME counter, and
 * one MTIMECMP per hart, numbered by the hart's position among the machine
 * timer interrupts the node lists. Without a node the Kconfig geometry
 * applies, with hart ids counted from TIMER_ACLINT_MTIMER_FIRST_HART.
 */

#include <core/hart.h>
#include <driver.h>
#include <fdt_util.h>
#include <io.h>
#include <memregion.h>
#include <timer.h>
#include <types_ext.h>
#include <util.h>

#define CLINT_MTIMECMP_OFFSET 0x4000
#define CLINT_MTIME_OFFSET 0xbff8

static vaddr_t mtime;
static vaddr_t mtimecmp_base;
/* Which MTIMECMP belongs to a hart (by hart index), -1: none. */
#define ACLINT_MAX_HARTS 4095
static int mtimecmp_of[CONFIG_PLATFORM_HART_COUNT];

/* 0: this hart has none. */
static vaddr_t mtimecmp(void)
{
	int idx = mtimecmp_of[this_hart_index()];

	return idx < 0 ? 0 : mtimecmp_base + 8 * (vaddr_t)idx;
}

/*
 * A 64-bit hart takes the registers whole, the way they are defined. That
 * is not only shorter: there are devices that write all of a register
 * whatever part of it the access names (the CLINT of the CVA6 APU on a
 * 64-bit core), where a compare value written in halves ends up as its
 * last half and whatever the bus carried next to it. The T-Head C900
 * timers are the other way round and only take 32-bit accesses, which is
 * all a 32-bit hart has anyway.
 */
static bool halves = __RISCV_XLEN__ == 32;

static uint64_t aclint_mtimer_now(void)
{
	uint32_t hi = 0, lo = 0;

#if __RISCV_XLEN__ == 64
	if (!halves)
		return io_read64(mtime);
#endif
	do {
		hi = io_read32(mtime + 4);
		lo = io_read32(mtime);
	} while (hi != io_read32(mtime + 4));
	return reg_pair_to_64(hi, lo);
}

static void aclint_mtimer_set_event(uint64_t when)
{
	vaddr_t cmp = mtimecmp();

	if (!cmp)
		return;
#if __RISCV_XLEN__ == 64
	if (!halves) {
		io_write64(cmp, when);
		return;
	}
#endif
	/* Keep the compare value in the future while it is half-written. */
	io_write32(cmp, ~U(0));
	io_write32(cmp + 4, high32_from_64(when));
	io_write32(cmp, (uint32_t)when);
}

static void aclint_mtimer_stop_event(void)
{
	aclint_mtimer_set_event(~ULL(0));
}

static const struct timer_ops aclint_mtimer_ops = {
	.name = "aclint-mtimer",
	.now = aclint_mtimer_now,
	.set_event = aclint_mtimer_set_event,
	.stop_event = aclint_mtimer_stop_event,
};

static int aclint_mtimer_probe(const void *fdt, int node)
{
	uint64_t mtime_addr = 0, cmp_addr = 0;
	unsigned int harts = 0;
	int registers = 0;

	if (mtime)
		return 0; /* one time base is all the firmware uses */

	if (node < 0) {
		/* No address to fall back on: no tree, no timer. */
		if (!CONFIG_TIMER_ACLINT_MTIMER_MTIME_ADDR)
			return 0;
		mtime_addr = CONFIG_TIMER_ACLINT_MTIMER_MTIME_ADDR;
		cmp_addr = CONFIG_TIMER_ACLINT_MTIMER_MTIMECMP_ADDR;
		harts = CONFIG_PLATFORM_HART_COUNT;
		/* Registers in hart id order, from the first hart's on. */
		for (unsigned int i = 0; i < harts; i++) {
			unsigned long pos = ~UL(0);

			if (hart_by_index(i))
				pos = hart_id_of(i) -
				      CONFIG_TIMER_ACLINT_MTIMER_FIRST_HART;

			/*
			 * A device has 4095 of them at most: no register, no
			 * timer there.
			 */
			mtimecmp_of[i] = pos < ACLINT_MAX_HARTS ? (int)pos : -1;
		}
	} else {
		if (!fdt_node_check_compatible(fdt, node, "andestech,plmt0")) {
			/*
			 * The Andes machine timer: MTIME, and the MTIMECMPs
			 * right after it.
			 */
			if (fdt_reg(fdt, node, 0, &mtime_addr, NULL))
				return -1;
			cmp_addr = mtime_addr + 8;
		} else if (!fdt_node_check_compatible(fdt, node,
						      "riscv,aclint-mtimer")) {
			/* "reg": MTIME, then the MTIMECMP array. */
			if (fdt_reg(fdt, node, 0, &mtime_addr, NULL) ||
			    fdt_reg(fdt, node, 1, &cmp_addr, NULL))
				return -1;
		} else {
			if (fdt_reg(fdt, node, 0, &cmp_addr, NULL))
				return -1;
			mtime_addr = cmp_addr + CLINT_MTIME_OFFSET;
			cmp_addr += CLINT_MTIMECMP_OFFSET;
		}
		if (!fdt_node_check_compatible(fdt, node,
					       "thead,c900-aclint-mtimer"))
			halves = true;
		harts = fdt_hart_positions(fdt, node, IRQ_M_TIMER, hart_index,
					   mtimecmp_of,
					   CONFIG_PLATFORM_HART_COUNT);
		if (!harts)
			return -1;
		timer_frequency_from_fdt(fdt);
	}

	mtime = (vaddr_t)mtime_addr;
	mtimecmp_base = (vaddr_t)cmp_addr;
	timer_register(&aclint_mtimer_ops);
	/*
	 * S-mode has the time CSR: these registers are the firmware's, every
	 * one a hart of ours uses, wherever in the array the tree has it.
	 */
	for (unsigned int i = 0; i < CONFIG_PLATFORM_HART_COUNT; i++)
		registers = MAX(registers, mtimecmp_of[i] + 1);
	memregion_add(mtimecmp_base, UL(8) * (unsigned long)registers,
		      MEMREGION_MMODE_RW);
	memregion_add((unsigned long)mtime_addr, 8, MEMREGION_MMODE_RW);
	return 0;
}

static const char *const aclint_mtimer_compatible[] = {
	"riscv,aclint-mtimer",
	"riscv,clint0",
	"sifive,clint0",
	"andestech,plmt0",
	"thead,c900-aclint-mtimer",
	NULL,
};

DRIVER_DEFINE(aclint_mtimer) = {
	.name = "aclint-mtimer",
	.compatible = aclint_mtimer_compatible,
	.probe_without_node = true,
	.probe = aclint_mtimer_probe,
};
