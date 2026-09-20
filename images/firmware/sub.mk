# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The RISC-V Trusted Firmware contributors

srcs-y += main.c
srcs-$(CONFIG_FIRMWARE_FDT_FIXUP) += fdt_fixup.c
