# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The RISC-V Trusted Firmware contributors

images-$(CONFIG_IMAGE_FIRMWARE) += firmware

firmware-dirs     := arch/riscv arch/riscv/runtime lib drivers services \
		    platform/$(CONFIG_PLATFORM_DIR) images/firmware
firmware-ldscript := $(SRCTREE)/images/firmware/firmware.ld.S
firmware-cppflags := -DIMAGE_FIRMWARE -DIMAGE_HEAP

# Position-independent: linked for FIRMWARE_LOAD_ADDR, runs wherever it is put.
ifneq ($(CONFIG_FIRMWARE_PIE),)
firmware-cppflags += -DIMAGE_PIE -DIMAGE_LINK_ADDR=CONFIG_FIRMWARE_LOAD_ADDR
# C only: in assembly 'la' must stay PC-relative, the GOT is not usable
# before the relocations are applied.
firmware-cflags   := -fpie
firmware-ldflags  := -pie --no-dynamic-linker -z notext
endif
