// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/*
 * Device tree fix-ups for the next stage.
 *
 * The firmware's memory is fenced off by PMP, but it lies inside what the
 * device tree describes as RAM: without a /reserved-memory entry an
 * operating system hands those pages out and faults on first use. The
 * entry is "no-map" so that the memory does not end up in a linear
 * mapping either, where speculative accesses could reach it. The same goes
 * for an RPMI shared memory transport carved out of RAM.
 */

#include <core/hart.h>
#include <core/hsm.h>
#include <domain.h>
#include <driver.h>
#include <fdt_util.h>
#include <irqchip.h>
#include <libfdt.h>
#include <log.h>
#include <memregion.h>
#include <stdio.h>
#include <string.h>
#include <util.h>
#include <timer.h>

#include "fdt_fixup.h"

/* Room for what the platform and the fix-up add, with some to spare. */
#define FDT_ROOM 4096

static int cells_of(const void *fdt, int node, const char *prop, int dflt)
{
	const fdt32_t *val = fdt_getprop(fdt, node, prop, NULL);

	return val ? (int)fdt32_to_cpu(*val) : dflt;
}

static void put_cells(fdt32_t **p, int cells, uint64_t val)
{
	for (int i = cells - 1; i >= 0; i--, val >>= 32)
		(*p)[i] = cpu_to_fdt32((uint32_t)val);
	*p += cells;
}

static int reserve(void *fdt, const char *what, uint64_t base, uint64_t size)
{
	int ac = cells_of(fdt, 0, "#address-cells", 2);
	int sc = cells_of(fdt, 0, "#size-cells", 1);
	fdt32_t reg[4] = {}, *p = reg;
	char name[32] = {};
	int parent = 0, node = 0, rc = 0;

	parent = fdt_path_offset(fdt, "/reserved-memory");
	if (parent < 0) {
		parent = fdt_add_subnode(fdt, 0, "reserved-memory");
		if (parent < 0)
			return parent;
		rc = fdt_setprop_u32(fdt, parent, "#address-cells",
				     (uint32_t)ac);
		if (!rc)
			rc = fdt_setprop_u32(fdt, parent, "#size-cells",
					     (uint32_t)sc);
		if (!rc)
			rc = fdt_setprop_empty(fdt, parent, "ranges");
		if (rc)
			return rc;
	} else {
		ac = cells_of(fdt, parent, "#address-cells", ac);
		sc = cells_of(fdt, parent, "#size-cells", sc);
	}
	if (ac < 1 || ac > 2 || sc < 1 || sc > 2)
		return -FDT_ERR_BADNCELLS;

	snprintf(name, sizeof(name), "%s@%llx", what, (unsigned long long)base);
	node = fdt_add_subnode(fdt, parent, name);
	if (node < 0)
		return node;
	put_cells(&p, ac, base);
	put_cells(&p, sc, size);
	rc = fdt_setprop(fdt, node, "reg", reg,
			 (ac + sc) * (int)sizeof(fdt32_t));
	if (!rc)
		rc = fdt_setprop_empty(fdt, node, "no-map");
	return rc;
}

unsigned long fdt_prepare(unsigned long fdt)
{
	unsigned long dst = CONFIG_FIRMWARE_FDT_ADDR ?
				    CONFIG_FIRMWARE_FDT_ADDR : fdt;
	unsigned long size = 0;
	int rc = 0;

	if (!fdt_valid((const void *)fdt)) {
		pr_warn("fdt: no valid device tree at %lx\n", fdt);
		return 0;
	}

	/* The tree grows in place unless the configuration gives it a home. */
	size = fdt_totalsize((void *)fdt) + FDT_ROOM;
	if (!smode_range_ok(dst, size)) {
		pr_warn("fdt: %lx+%lx overlaps the firmware\n", dst, size);
		return 0;
	}
	rc = fdt_open_into((void *)fdt, (void *)dst, (int)size);
	if (rc) {
		pr_warn("fdt: cannot make room: %s\n", fdt_strerror(rc));
		return 0;
	}
	return dst;
}

/* The harts the firmware does not manage are not the next stage's either. */
static int disable_unmanaged_harts(void *fdt)
{
	int cpus = fdt_path_offset(fdt, "/cpus"), cpu = 0, rc = 0;
	uint64_t hartid = 0;

	if (cpus < 0)
		return 0;
	fdt_for_each_subnode(cpu, fdt, cpus) {
		const char *type = fdt_getprop(fdt, cpu, "device_type", NULL);

		if (!type || strcmp(type, "cpu") ||
		    fdt_reg(fdt, cpu, 0, &hartid, NULL) ||
		    hart_valid((unsigned long)hartid))
			continue;
		rc = fdt_node_disable(fdt, cpu);
		if (rc)
			return rc;
	}
	return 0;
}

/*
 * Zicntr: cycle, time and instret readable below M-mode. The firmware makes
 * them so whether the hart does or not, time from the timer where the CSR
 * is missing and the other two from the machine counters, so a cpu node
 * that lists its extensions and leaves zicntr out gets it added. A tree
 * with only the riscv,isa string is left as it is: the list is not the
 * firmware's to start.
 */
static int claim_zicntr(void *fdt)
{
	const char *prop = "riscv,isa-extensions";
	int cpus = fdt_path_offset(fdt, "/cpus"), cpu = 0, len = 0, rc = 0;

	if (cpus < 0 || !(hart_has(HART_FEAT_TIME_CSR) || timer_available()))
		return 0;
	fdt_for_each_subnode(cpu, fdt, cpus) {
		const char *type = fdt_getprop(fdt, cpu, "device_type", NULL);
		const char *ext = fdt_getprop(fdt, cpu, prop, &len);

		if (!type || strcmp(type, "cpu") || !ext ||
		    !fdt_node_enabled(fdt, cpu) ||
		    fdt_stringlist_contains(ext, len, "zicntr"))
			continue;
		rc = fdt_appendprop(fdt, cpu, prop, "zicntr",
				    (int)sizeof("zicntr"));
		if (rc)
			return rc;
	}
	return 0;
}

/*
 * Machine-only and shared regions that lie in RAM: an OS would allocate them.
 */
static int reserve_memregions(void *fdt)
{
	unsigned long base = 0, size = 0;
	enum memregion_kind kind = 0;
	int rc = 0;

	for (unsigned int i = 0; memregion_get(i, &base, &size, &kind); i++) {
		/* The image is reserved as a whole, W^X split or not. */
		if (base >= firmware_base() &&
		    base < firmware_base() + CONFIG_FIRMWARE_SIZE)
			continue;
		if (!fdt_range_is_memory(fdt, base, size))
			continue;
		rc = reserve(fdt, "firmware-shmem", base, size);
		if (rc)
			return rc;
	}
	return 0;
}

#ifdef CONFIG_DOMAINS
/* Memory the boot hart's domain is kept out of: another domain's, mostly. */
static int reserve_domain_regions(void *fdt)
{
	const struct domain *dom = this_domain();
	int rc = 0;

	for (unsigned int i = 0; i < dom->nr_regions; i++) {
		const struct domain_region *r = &dom->regions[i];

		if ((r->perm & DOMAIN_PERM_SU_RWX) || r->mmio ||
		    r->order >= __RISCV_XLEN__ ||
		    !fdt_range_is_memory(fdt, r->base, BIT64(r->order)))
			continue;
		rc = reserve(fdt, "domain", r->base, BIT64(r->order));
		if (rc)
			return rc;
	}
	return domains_fdt_fixup(fdt);
}
#else
static int reserve_domain_regions(void *fdt)
{
	return 0;
}
#endif

/*
 * An idle state is a suspend type ("riscv,sbi-suspend-param") an operating
 * system will ask for: one the firmware would refuse is better not offered.
 */
static int disable_idle_states(void *fdt)
{
	const char *compatible = "riscv,idle-state";
	int node = -1, rc = 0;

	for (;;) {
		node = fdt_node_offset_by_compatible(fdt, node, compatible);
		if (node < 0)
			break;
		uint32_t type =
			fdt_prop_u32(fdt, node, "riscv,sbi-suspend-param", 0);

		if (!fdt_node_enabled(fdt, node) ||
		    !hsm_suspend_type_check(type))
			continue;
		pr_info("fdt: idle state %s (suspend type %x) is not supported, disabled\n",
			fdt_get_name(fdt, node, NULL), type);
		rc = fdt_node_disable(fdt, node);
		if (rc)
			return rc;
	}
	return 0;
}

void fdt_fixup(void *fdt)
{
	int rc = reserve(fdt, "firmware", firmware_base(),
			 CONFIG_FIRMWARE_SIZE);

	if (!rc)
		rc = reserve_memregions(fdt);
	if (!rc)
		rc = irqchip_fdt_fixup(fdt);
	if (!rc)
		rc = drivers_fdt_fixup(fdt);
	if (!rc)
		rc = disable_unmanaged_harts(fdt);
	if (!rc)
		rc = claim_zicntr(fdt);
	if (!rc)
		rc = disable_idle_states(fdt);
	if (!rc)
		rc = reserve_domain_regions(fdt);
	if (rc)
		pr_warn("fdt: fix-up failed: %s\n", fdt_strerror(rc));
	fdt_pack(fdt);
}
