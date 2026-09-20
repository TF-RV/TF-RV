# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The RISC-V Trusted Firmware contributors

images-$(CONFIG_IMAGE_FIRMWARE) += firmware

firmware-dirs     := arch/riscv arch/riscv/runtime lib drivers services \
		    platform/$(CONFIG_PLATFORM_DIR) images/firmware
firmware-ldscript := $(SRCTREE)/images/firmware/firmware.ld.S
firmware-cppflags := -DIMAGE_FIRMWARE
