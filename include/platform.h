/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdbool.h>

/*
 * Interface every platform/<vendor>/<board>/ implements.
 */

/*
 * Boot hart, before anything else: bring up the console. 'fdt' is what the
 * previous stage passed, unchecked (it may be anything, or NULL).
 */
void plat_early_init(const void *fdt);

/*
 * Boot hart, firmware only, before the drivers look at the device tree: the
 * platform may complete it. The tree is writable and has room to grow.
 * 0 or a libfdt error.
 */
int plat_fdt_prepare(void *fdt);

/* Boot hart, after drivers and services are initialised. */
void plat_init(void);

/*
 * Smrnmi, on a platform that selects PLATFORM_RNMI_VECTORS. Where a hart
 * takes a resumable NMI, and an exception while one is being handled, is
 * the implementation's to say: point them at 'nmi' and 'exc' on the calling
 * hart, which may ask more than once. 0, or an error code when it cannot be
 * done; NMIs are enabled either way, since with them disabled every
 * exception in M-mode goes to that same vector.
 */
int plat_rnmi_install(void (*nmi)(void), void (*exc)(void));
/*
 * A resumable NMI on the calling hart, 'cause' being mncause, with the
 * interrupted register file; true when dealt with. On the hart's M-mode
 * stack, or below the interrupted M-mode code's: short and to the point.
 */
struct trap_regs;
bool plat_rnmi(struct trap_regs *regs, unsigned long cause);

#endif
