// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/*
 * OpenHW Group CVA6 APU: the FPGA SoC of the CVA6 repository (corev_apu,
 * release v5.3.0), a cv64a6 core with a CLINT, a PLIC and a 16550 UART.
 * U-Boot SPL starts the firmware and describes all of it in the device
 * tree it hands over, which is where the drivers take it from; without a
 * tree the configuration has the addresses.
 *
 * The SoC has no reset or power-off device, and so no system reset
 * extension.
 */

#include <platform.h>
#include <serial.h>

void plat_early_init(const void *fdt)
{
	serial_console_init(fdt);
}

int plat_fdt_prepare(void *fdt)
{
	return 0;
}

void plat_init(void)
{
}
