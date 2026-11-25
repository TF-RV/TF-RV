// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/*
 * Resumable non-maskable interrupts (Smrnmi). The hart takes one at a
 * vector of the implementation's choosing, with mnepc, mncause and
 * mnstatus telling where from, and NMIE clear until mnret; an exception
 * meanwhile goes to a second such vector. The platform is the one to
 * know where they are (<platform.h>).
 */

#include <core/hart.h>
#include <core/trap.h>
#include <log.h>
#include <platform.h>

void rnmi_hart_init(void)
{
	if (!hart_has(HART_FEAT_SMRNMI))
		return;
	/* The NMI entry finds the hart here, whatever tp holds. */
	csr_write(CSR_MNSCRATCH, (unsigned long)this_hart());
#ifdef CONFIG_PLATFORM_RNMI_VECTORS
	if (plat_rnmi_install(_rnmi_entry, _trap_entry))
		pr_warn("hart %lu: the NMI vectors could not be set\n",
			this_hartid());
#endif
	/* The entry code has set NMIE; a hart coming back from reset too. */
	csr_set(CSR_MNSTATUS, MNSTATUS_NMIE);
}

void rnmi_handler(struct trap_regs *regs)
{
	unsigned long cause = csr_read(CSR_MNCAUSE);

#ifdef CONFIG_PLATFORM_RNMI_VECTORS
	if (plat_rnmi(regs, cause))
		return;
#endif
	pr_err("hart %lu: resumable NMI, cause %#lx, nobody to take it\n",
	       this_hartid(), cause);
	trap_fatal(regs, "resumable NMI");
}
