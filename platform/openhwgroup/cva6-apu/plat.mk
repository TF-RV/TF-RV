# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The RISC-V Trusted Firmware contributors

#
# CVA6 APU: Make hooks. 'make run' boots the build on QEMU virt, which has
# its CLINT, PLIC and 16550 where the APU has them and hands the firmware a
# device tree of its own to find them by: the same image, the same drivers,
# a hart without Sstc, H and V like the CVA6, and no more PMP entries than
# it (RISCV_PMP_COUNT). The S-mode test payload is the next stage when it
# is built.

# The cv32a6 of the FPGA build has no PMP at all, and QEMU's hart would
# keep S-mode out of everything with entries that nothing programs.
ifeq ($(CONFIG_RISCV_PMP_COUNT),0)
qemu-pmp := ,pmp=off
endif

QEMU      ?= qemu-system-riscv$(XLEN)
QEMU_MEM  ?= 256
QEMU_CPU  ?= rv$(XLEN),sstc=off,h=off,v=off$(qemu-pmp)
QEMU_ARGS ?=

qemu-images = -bios $(1)/tf-rv.bin
ifneq ($(CONFIG_IMAGE_SBITEST),)
qemu-images += -device loader,file=$(1)/tf-rv-test.bin,addr=$(CONFIG_SBITEST_LOAD_ADDR)
endif

define plat-run
	$(QEMU) -M virt -cpu $(QEMU_CPU) -nographic -smp 1 -m $(QEMU_MEM) \
		$(call qemu-images,$(1)) $(QEMU_ARGS)
endef
