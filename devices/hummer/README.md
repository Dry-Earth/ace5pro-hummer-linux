# OnePlus Ace 5 Pro (hummer, PKR110)

Bring-up of linux-perpetua on the OnePlus Ace 5 Pro. The device is not
upstream yet; this directory is the working port.

## What the device is

| | |
|---|---|
| SoC | Qualcomm SM8750 (sunp), as the OnePlus Pad 3 (`erhai`) |
| Display | BOE AA590-P-3-A0020, 1264x2780 AMOLED, command mode, DSC 1.2 (632x20, 2 slices, 10 bpc / 8 bpp), one DSI link, four lanes, reset GPIO 98, TE GPIO 86 (`mdp_vsync`). VDDIO 1.8 V (L12B), VCI 3.0 V (L13B), VDDDR switched by PM8550VE-F GPIO 7 |
| Touch | Synaptics S3910 (TouchComm) on SPI4, IRQ GPIO 162, reset GPIO 161, 1.8 V (L4B) / 2.8 V (L16B) |
| Charging | SC8517 / SuperVOOC (hub i2c8), BQ27541 pack gauge (hub i2c1), ADSP VOOC PHY |
| Fingerprint | JIIOV `uff_jv` trusted app through `/dev/tee_fp` (TODO) |
| Audio | WCD939x codec with two SIA9177 amplifiers (TODO, no driver yet) |
| NFC | NXP SN220T (unsupported by perpetua) |
| USB-C DP | Not wired: the vendor tree keeps `usb_qmp_dp_phy` disabled |

## Status (2026-12)

| Piece | State |
|---|---|
| `device`, `kernel.config` | added |
| Device tree | added, derived from `sm8750-oneplus-erhai.dts`; identity, handoff project id (24811), framebuffer, panel, touchscreen and the real buses are hummer's; the tablet-only nodes have been pruned (see below) |
| Boot | kernel boots to userspace (the shared init_boot runs, then the Denial rescue) |
| AA590 panel driver | ported from the giulia AA577 driver: vendor reset sequence, 614-packet vendor init, DSC PPS and the qcom DSC 1.2 RC fixup; requires the TE line muxed to `mdp_vsync` (command mode) |
| S3910 touchscreen | existing `synaptics_tcm_spi` driver; `CONFIG_SPI_QCOM_GENI` built in (the boot initramfs carries no modules) |
| USB gadget | dwc3 fixed in peripheral mode without the UCSI role switch (needs ADSP); CONFIGFS/ACM/ECM built in |
| UFS | UFS host and PHY enabled; all GPT partitions appear by PARTNAME |
| i2c hub QUP (`geniqup@9c0000`) | disabled: its AHB clock is not up and `geni_i2c_init` aborts with a synchronous external abort; takes the charger, gauge and speaker buses with it |
| GPU | drivers built in; needs `gen80000_{aqe.fw,gmu.bin,sqe.fw,zap.mbn}` in the phonewave boot tail |
| ADSP / CDSP / SOCCP remoteprocs | disabled in the DTS for now; the ADSP/CDSP firmware is bound from the stock modem partition by the phonewave tail |
| Wi-Fi/Bluetooth (WCN7860, PCIe0) | PCIe and the PMU sequencer not enabled yet; Bluetooth firmware is in the tail |
| Fingerprint, audio, cameras, NFC | not started |

The DTS pruned the tablet leftovers against the stock tree: the two KTZ8868
backlight buses, the six AW88261 amplifiers and their sound link, the CPS8601
stylus charger and its boost, the SC8547 charge pumps and the vooc-phy block,
the Pixelworks VPU, the pogo keyboard UART, the unused pinctrl states and the
aliases.

The boot image can carry an erofs tail after the kernel with the modules and
the phonewave device firmware (`phonewave/devices/hummer`). The first images
carried none: `CONFIG_USB_CONFIGFS`, the WCD939x switch, the touch driver and
the GENI SPI controller are built in so the init_boot install screen works
without it.

## Build

```sh
ARCH=arm64 LLVM=1 devices/config hummer ../build-hummer
make ARCH=arm64 LLVM=1 O=../build-hummer LOCALVERSION=-devices1-hummer \
	-j$(nproc) Image modules dtbs
devices/check hummer ../build-hummer
```

The `hummer` GitHub Actions workflow (`.github/workflows/hummer.yml`) runs
exactly this on pushes to the `hummer` branch and uploads
`release/devices-1-hummer`, the folder that
`phonewave/devices/hummer/boot/build-boot.sh` consumes.

The kernel Image is the payload of a boot v4 image on this family
(`BOARD_BOOTIMAGE_PARTITION_SIZE` 100663296, `header_size` 1584, no boot
signature). An image can be made without any local Android tooling:
`mkboot.mjs` in the port's notes writes the header, the Image and the zero
fill, byte-identical to what LineageOS' mkbootimg writes here. It leaves out
the AVB hash footer, which an unlocked bootloader does not check.

## Next milestones

1. Boot the Denial OS root (`userdata.img` from the release) on the phone and
   install from the rescue screen.
2. Enable the ADSP and CDSP remoteprocs (firmware already bound) — the ADSP
   brings up pmic-glink/UCSI (USB role switch, charging), audio and the modem;
   the CDSP carries the NPU.
3. Fix the i2c hub QUP AHB clock so the charger (SC8517), gauge (BQ27541) and
   the two SIA9177 speaker amplifiers on hub i2c buses work.
4. Wi-Fi/Bluetooth (WCN7860, PCIe0) with the WCN7860 firmware set.
5. Audio: SIA9177 amplifier driver, UCM/topology.
6. Suspend, fingerprint (`CONFIG_TEE_FP`, `tee-fp` node, `/dev/fp_illumination`),
   cameras, NFC.
