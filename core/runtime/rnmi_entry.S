/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/*
 * Resumable NMI entry (Smrnmi): save the register file, call
 * rnmi_handler(struct trap_regs *), restore and mnret. mnscratch holds the
 * hart (rnmi_hart_init()), since tp is the interrupted context's below
 * M-mode. The frame goes on the hart's M-mode stack when the interrupted
 * code ran below M-mode, below its frame when it was M-mode code: an NMI
 * comes at any point, the trap handler's included. mnepc and mnstatus
 * take the frame's epc and status slots. mscratch is made 0, the M-mode
 * convention, while the handler runs, so that an exception in it, which
 * goes to the trap entry with NMIE clear, finds a stack and not the
 * interrupted context's.
 */

#include <core/hart.h>
#include <core/trap.h>
#include <riscv/csr.h>
#include <util.h>

	.section .text.trap, "ax", %progbits
	.balign	4
	.globl _rnmi_entry
_rnmi_entry:
	csrrw	tp, CSR_MNSCRATCH, tp
	REG_S	t0, HART_RNMI_TMP(tp)
	REG_S	sp, HART_RNMI_SP(tp)
	csrr	t0, CSR_MNSTATUS
	srli	t0, t0, MNSTATUS_MNPP_SHIFT
	andi	t0, t0, 3
	addi	t0, t0, -PRV_M
	beqz	t0, 1f
	/* From below M-mode: the M-mode stack is free. */
	REG_L	sp, HART_M_SP(tp)
1:	addi	sp, sp, -TRAP_REGS_SIZE
	REG_L	t0, HART_RNMI_SP(tp)
	REG_S	t0, TRAP_REGS_sp(sp)
	REG_L	t0, HART_RNMI_TMP(tp)
	REG_S	t0, TRAP_REGS_t0(sp)
	/* The interrupted tp, and mnscratch holds the hart again. */
	csrrw	t0, CSR_MNSCRATCH, tp
	REG_S	t0, TRAP_REGS_tp(sp)
	REG_S	ra, TRAP_REGS_ra(sp)
	REG_S	gp, TRAP_REGS_gp(sp)
	REG_S	t1, TRAP_REGS_t1(sp)
	REG_S	t2, TRAP_REGS_t2(sp)
	REG_S	s0, TRAP_REGS_s0(sp)
	REG_S	s1, TRAP_REGS_s1(sp)
	REG_S	a0, TRAP_REGS_a0(sp)
	REG_S	a1, TRAP_REGS_a1(sp)
	REG_S	a2, TRAP_REGS_a2(sp)
	REG_S	a3, TRAP_REGS_a3(sp)
	REG_S	a4, TRAP_REGS_a4(sp)
	REG_S	a5, TRAP_REGS_a5(sp)
	REG_S	a6, TRAP_REGS_a6(sp)
	REG_S	a7, TRAP_REGS_a7(sp)
	REG_S	s2, TRAP_REGS_s2(sp)
	REG_S	s3, TRAP_REGS_s3(sp)
	REG_S	s4, TRAP_REGS_s4(sp)
	REG_S	s5, TRAP_REGS_s5(sp)
	REG_S	s6, TRAP_REGS_s6(sp)
	REG_S	s7, TRAP_REGS_s7(sp)
	REG_S	s8, TRAP_REGS_s8(sp)
	REG_S	s9, TRAP_REGS_s9(sp)
	REG_S	s10, TRAP_REGS_s10(sp)
	REG_S	s11, TRAP_REGS_s11(sp)
	REG_S	t3, TRAP_REGS_t3(sp)
	REG_S	t4, TRAP_REGS_t4(sp)
	REG_S	t5, TRAP_REGS_t5(sp)
	REG_S	t6, TRAP_REGS_t6(sp)
	REG_S	zero, TRAP_REGS_zero(sp)
	csrr	t0, CSR_MNEPC
	REG_S	t0, TRAP_REGS_mepc(sp)
	csrr	t0, CSR_MNSTATUS
	REG_S	t0, TRAP_REGS_mstatus(sp)
	csrrw	t0, mscratch, zero
	REG_S	t0, HART_RNMI_MSCRATCH(tp)

.option push
.option norelax
	la	gp, __global_pointer$
.option pop

	mv	a0, sp
	call	rnmi_handler

	REG_L	t0, HART_RNMI_MSCRATCH(tp)
	csrw	mscratch, t0
	REG_L	t0, TRAP_REGS_mstatus(sp)
	csrw	CSR_MNSTATUS, t0
	REG_L	t0, TRAP_REGS_mepc(sp)
	csrw	CSR_MNEPC, t0
	REG_L	ra, TRAP_REGS_ra(sp)
	REG_L	gp, TRAP_REGS_gp(sp)
	REG_L	tp, TRAP_REGS_tp(sp)
	REG_L	t0, TRAP_REGS_t0(sp)
	REG_L	t1, TRAP_REGS_t1(sp)
	REG_L	t2, TRAP_REGS_t2(sp)
	REG_L	s0, TRAP_REGS_s0(sp)
	REG_L	s1, TRAP_REGS_s1(sp)
	REG_L	a0, TRAP_REGS_a0(sp)
	REG_L	a1, TRAP_REGS_a1(sp)
	REG_L	a2, TRAP_REGS_a2(sp)
	REG_L	a3, TRAP_REGS_a3(sp)
	REG_L	a4, TRAP_REGS_a4(sp)
	REG_L	a5, TRAP_REGS_a5(sp)
	REG_L	a6, TRAP_REGS_a6(sp)
	REG_L	a7, TRAP_REGS_a7(sp)
	REG_L	s2, TRAP_REGS_s2(sp)
	REG_L	s3, TRAP_REGS_s3(sp)
	REG_L	s4, TRAP_REGS_s4(sp)
	REG_L	s5, TRAP_REGS_s5(sp)
	REG_L	s6, TRAP_REGS_s6(sp)
	REG_L	s7, TRAP_REGS_s7(sp)
	REG_L	s8, TRAP_REGS_s8(sp)
	REG_L	s9, TRAP_REGS_s9(sp)
	REG_L	s10, TRAP_REGS_s10(sp)
	REG_L	s11, TRAP_REGS_s11(sp)
	REG_L	t3, TRAP_REGS_t3(sp)
	REG_L	t4, TRAP_REGS_t4(sp)
	REG_L	t5, TRAP_REGS_t5(sp)
	REG_L	t6, TRAP_REGS_t6(sp)
	REG_L	sp, TRAP_REGS_sp(sp)
	.word	0x70200073 /* mnret */
