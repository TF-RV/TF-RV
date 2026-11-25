# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The RISC-V Trusted Firmware contributors

images-$(CONFIG_IMAGE_FIRMWARE) += firmware

# The product: the output files carry the project's name alone.
firmware-file     := tf-rv
firmware-dirs     := core core/runtime lib drivers services \
		    platform/$(CONFIG_PLATFORM_DIR) images/firmware
firmware-ldscript := $(SRCTREE)/images/firmware/firmware.ld.S
firmware-cppflags := -DIMAGE_FIRMWARE -DIMAGE_HEAP

# Position-independent: linked for FIRMWARE_LOAD_ADDR, runs wherever it is put.
# That takes a linker that can make a PIE: ld.lld, or GNU ld built with
# shared library support, which the bare-metal binutils of a distribution
# often is not (LD=riscv64-linux-gnu-ld is one that is). Without one the
# firmware is linked for FIRMWARE_LOAD_ADDR alone, and the build says so.
ifneq ($(CONFIG_FIRMWARE_PIE),)
ifneq ($(call ld-option,-pie),)
firmware-cppflags += -DIMAGE_PIE -DIMAGE_LINK_ADDR=CONFIG_FIRMWARE_LOAD_ADDR
# C only: in assembly 'la' must stay PC-relative, the GOT is not usable
# before the relocations are applied.
firmware-cflags   := -fpie
firmware-ldflags  := -pie --no-dynamic-linker -z notext
else
$(warning $(LD) cannot link a position-independent image: the firmware is linked for FIRMWARE_LOAD_ADDR alone)
endif
endif
