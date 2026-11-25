# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The RISC-V Trusted Firmware contributors

images-$(CONFIG_IMAGE_LOADER) += loader

loader-file     := tf-rv-loader
# Console only: the runtime drivers (timer, IPI, reset) need the firmware.
loader-dirs     := core lib drivers/core drivers/serial \
		   platform/$(CONFIG_PLATFORM_DIR) images/loader
loader-ldscript := $(SRCTREE)/images/loader/loader.ld.S
loader-cppflags := -DIMAGE_LOADER
