# OpenHW Group CVA6 APU

The CVA6 APU is the FPGA SoC of the
[CVA6 repository](https://github.com/openhwgroup/cva6) (`corev_apu/fpga`):
a CVA6 core, a CLINT, a PLIC, a 16550 UART, and an SD card behind a SPI
controller. It only exists as an FPGA design, so what is supported is a
release of it, built for a board:

| Configuration | Core | Release | Board |
|---------------|------|---------|-------|
| `cv64a6_genesys2_defconfig` | cv64a6 (`cv64a6_imafdc_sv39`) | [v5.3.0](https://github.com/openhwgroup/cva6/releases/tag/v5.3.0) | Digilent Genesys 2 |
| `cv32a6_genesys2_defconfig` | cv32a6 (`cv32a6_ima_sv32_fpga`) | v5.3.0 | Digilent Genesys 2 |

Their device trees say so in their root compatibles,
`openhwgroup,cv64a6-genesys2-v5.3.0` or
`openhwgroup,cv32a6-genesys2-v5.3.0`, and `openhwgroup,cva6-apu-v5.3.0`.
`platform/openhwgroup/cva6-apu` makes the firmware the M-mode firmware of
the SoC: it provides the SBI to U-Boot and Linux and, on the cv64a6,
keeps its own memory out of their reach.

The cv32a6 of the FPGA build has no PMP entries: nothing keeps S-mode
out of the firmware's memory or domains apart. Its configuration sets
`CONFIG_INSECURE_NO_PMP`, the firmware says so at every boot, and the
SBI test payload, which checks that fence, is not built for it.

## The SoC

| | |
|-|-|
| Core | cv64a6: RV64IMAFDC, Sv39, M/S/U, 8 PMP entries, 8-byte grain |
| | cv32a6: RV32IMA, Sv32, M/S/U, no PMP |
| RAM | at `0x80000000`: 1 GiB with the cv64a6, 128 MiB with the cv32a6 |
| CLINT | `0x2000000`, mtime at 25 MHz (half the core clock) |
| PLIC | `0xc000000`, 30 sources |
| UART | `0x10000000`, 16550 with 32-bit registers 4 bytes apart, 115200 baud |

## Build

```
make cv64a6_genesys2_defconfig     # or cv32a6_genesys2_defconfig
make -j
```

`cv64a6_genesys2_defconfig` also builds the SBI test payload
([sbi.md](sbi.md)). A build for the board leaves it out:

```
echo '# CONFIG_IMAGE_SBITEST is not set' >> build/.config
make olddefconfig && make -j
```

`build/tf-rv.bin` is the firmware.

## Boot

The boot ROM of the bitstream copies the first partition of the SD card
to the start of RAM and jumps to it. That is U-Boot SPL, which loads the
firmware, U-Boot and the device tree from a FIT image and starts the
firmware with the hand-over block ([boot.md](boot.md)):

```
boot ROM -> U-Boot SPL (M-mode) -> firmware (M-mode) -> U-Boot (S-mode) -> Linux
            0x80000000             0x80100000           0x80400000
```

`tf-rv.bin` is the M-mode firmware image of U-Boot's FIT
(`openhwgroup_cv64a6_genesys2_spl_defconfig`). The platform's default
configuration follows from where the SPL puts things:

* The firmware is linked for `0x80100000` and has 1 MiB, up to
  `0x80200000`: its memory is one PMP NAPOT entry, a power of two that its
  address is a multiple of, and U-Boot has its first stack right below
  `0x80400000`.
* The next stage is at `0x80400000`, unless the hand-over block says
  otherwise.
* The device tree is the one of the FIT image, U-Boot's. The firmware
  fixes it up where the SPL put it, behind U-Boot, which is where U-Boot
  looks for its own: the firmware's memory is reserved in it, and U-Boot
  copies the reservation to the tree it gives Linux.
* Without a device tree, the configuration has the addresses of the UART
  and the CLINT.

The firmware's console is the UART, at 115200 baud, and stays the SBI
console of the next stage (`earlycon=sbi`).

## What the firmware does for the core

* **8 PMP entries** on the cv64a6. The firmware counts them at boot. Its own memory
  takes one and the CLINT three (the software interrupt and timer compare
  registers, and the counter 48 KiB further on); the next gives S-mode
  the rest of the machine.
* **`time` CSR.** The core has none: a read traps, and the firmware
  answers from the CLINT's counter. The supervisor's timer is the SBI's,
  on the M-mode timer (no Sstc).
* **Misaligned loads and stores** trap. The firmware emulates them, unless
  the supervisor has asked for the exceptions itself (FWFT), as Linux
  does.
* **Reset.** The SoC has no reset or power-off device, and the system
  reset extension is not offered: `reboot` and `poweroff` stop Linux and
  leave the board as it is.

## Domains: a trusted OS next to Linux

On the cv64a6 the machine can be partitioned ([domains.md](domains.md)). Of the 8 PMP
entries four are left for the regions of a domain: its own memory, the
rest of the machine, and two for regions that come and go at run time.

With a domain configuration in U-Boot's device tree the firmware starts a
trusted OS in a domain of its own. The hart boots there, and goes on to
U-Boot when the trusted OS has initialised and asks for its first request
([sbi.md](sbi.md), "RPMI served by the firmware"); from then on a request
of Linux takes the hart over and brings it back. U-Boot SPL loads the
trusted OS as one more image of the FIT. The build needs the message
proxy and the service groups the firmware serves between domains
(`CONFIG_MPXY`, `CONFIG_MPXY_RPMI_FW`, and `CONFIG_MPXY_RPMI_TEE` for
OP-TEE).

```dts
chosen {
    riscv-domains {
        compatible = "riscv,domain,config";

        tmem: tmem {
            compatible = "riscv,domain,memregion";
            base = <0x0 0xbc000000>;
            order = <24>;
        };
        tdomain: trusted-domain {
            compatible = "riscv,domain,instance";
            possible-harts = <&cpu0>;
            root-regions-inheritance = "all";
            regions = <&tmem 0x38>;
            next-addr = <0x0 0xbc000000>;
            riscv,entry-allowed-from = <&udomain>;
        };
        udomain: untrusted-domain {
            compatible = "riscv,domain,instance";
            possible-harts = <&cpu0>;
            root-regions-inheritance = "all";
            regions = <&tmem 0x0>;
            next-addr = <0x0 0x80400000>;
            riscv,entry-allowed-from = <&tdomain>;
            system-suspend-allowed;
        };
    };
};
```

The trusted domain's memory stays clear of the top of RAM: U-Boot
relocates itself there and keeps some 25 MiB under it for its heap and
stack (`CONFIG_SYS_MALLOC_LEN`, `CONFIG_STACK_SIZE`), and does not take a
reservation that overlaps them.
