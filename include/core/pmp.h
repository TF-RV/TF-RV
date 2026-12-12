/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

#ifndef CORE_PMP_H
#define CORE_PMP_H

#include <stdbool.h>
#include <stdint.h>
#include <types_ext.h>

/* mseccfg (Smepmp) */
#define CSR_MSECCFG 0x747
#define MSECCFG_MML 0x1
#define MSECCFG_MMWP 0x2
#define MSECCFG_RLB 0x4
#define MSECCFG_USEED 0x100 /* Zkr: the seed CSR for U-mode, for S-mode */
#define MSECCFG_SSEED 0x200

/* Raw access to PMP entry 'idx': pmpaddr as the CSR wants it, cfg = PMP_*. */
void pmp_entry_set(unsigned int idx, unsigned long pmpaddr, unsigned int cfg);
void pmp_entry_cfg(unsigned int idx, unsigned int cfg);

/*
 * Cover [base, base + size) from entry 'idx' on: one NAPOT entry when the
 * range allows it, else an OFF entry holding the base and a TOR entry.
 * Returns the number of entries used.
 */
unsigned int pmp_range_set(unsigned int idx, paddr_t base, paddr_size_t size,
			   unsigned int perm);
/* Entry 'idx' matches the whole address space. */
void pmp_all_set(unsigned int idx, unsigned int perm);

/*
 * What sticks of all ones written to the address register of entry 'idx',
 * which is left as it was: nothing, where the hart has no such entry.
 */
unsigned long pmp_entry_probe(unsigned int idx);

/* Program the calling hart's PMP from the memory regions (hart.c). */
void pmp_hart_init(void);
/*
 * What comes after the firmware's own entries: the regions of the domain the
 * calling hart runs, smallest first (<domain.h>). Again whenever the hart
 * changes domain.
 */
void pmp_domain_set(void);
/*
 * The granularity the hart's PMP works at, in bytes: 4, or what a probe of
 * pmpaddr says.
 */
void pmp_grain_set(unsigned long pmpaddr_ones);
unsigned long pmp_grain(void);
/* The entries the firmware programs: what the hart has of them. */
unsigned int pmp_entries(void);
/* Entries left for a domain's regions. */
unsigned int pmp_domain_entries(void);

/*
 * M-mode is about to touch S-mode memory directly (a buffer S-mode named
 * by physical address). Under Smepmp that needs a rule of its own, open
 * between begin and end; without it these do nothing. Not nestable.
 */
void *smode_access_begin(paddr_t addr, paddr_size_t size);
void smode_access_end(void);
/* One word written, from inside such an access as well: that one stays open. */
void smode_poke32(paddr_t addr, uint32_t val);

#endif
