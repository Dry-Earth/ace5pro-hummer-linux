# OnePlus Ace 5 Pro (hummer, PKR110)

First bring-up of linux-perpetua on the OnePlus Ace 5 Pro. The device is not
upstream yet; this directory is the working port.

## What the device is

| | |
|---|---|
| SoC | Qualcomm SM8750 (sunp), as the OnePlus Pad 3 (`erhai`) |
| Display | BOE AA590-P-3-A0020, 1264x2780 AMOLED, command mode, DSC 1.2 (632x20, 2 slices, 10 bpc / 8 bpp), one DSI link, four lanes, reset GPIO 98, TE GPIO 86. VDDIO 1.8 V (L12B), VCI 3.0 V (L13B), VDDDR switched by PM8550VE-F GPIO 7 |
| Touch | Synaptics S3910 (TouchComm) on SPI4, IRQ GPIO 162, reset GPIO 161, 1.8 V (L4B) / 2.8 V (L16B) |
| Charging | SC8547 / SuperVOOC, BQ27541 pack gauge, ADSP VOOC PHY |
| Fingerprint | JIIOV `uff_jv` trusted app through `/dev/tee_fp` (TODO) |
| Audio | WCD939x codec with two SIA9177 amplifiers (TODO, no driver yet) |
| NFC | NXP SN220T (unsupported by perpetua) |
| USB-C DP | Not wired: the vendor tree keeps `usb_qmp_dp_phy` disabled |

## Status (2026-12)

| Piece | State |
|---|---|
| `device`, `kernel.config` | added |
| Device tree | added, derived from `sm8750-oneplus-erhai.dts`; identity, handoff project id (24811), framebuffer, panel and touchscreen are hummer's |
| AA590 panel driver | first version: takes the panel over as the bootloader runs it, no reset, no vendor init sequence; display on/off and brightness |
| S3910 touchscreen | existing `synaptics_tcm_spi` driver, DTS only; built in, since the first images carry no boot tail |
| Tablet leftovers in the DTS | pogo keyboard, stylus charger, six AW88261 amplifiers, cameras and the second backlight are still described and will fail to probe; they are pruned as the bring-up reaches them |
| Fingerprint, audio, cameras, NFC | not started |

The panel driver deliberately never powers the panel down. It can blank it
(DISPLAY_OFF) and light it again, but a cold power cycle needs the vendor
initialization sequence translated from
`dsi-panel-AA590-P-3-A0020-dsc-cmd.dtsi`; until that exists, the panel stays
powered while suspended.

The first images carry no boot tail: `CONFIG_USB_CONFIGFS`, the WCD939x
Type-C switch and the touchscreen are built in so that the init_boot install
screen can answer over USB without modules. Once a tail with the modules is
built, they can go back to modules.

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

1. Boot to the shared init_boot rescue screen (USB fastboot) and then to
   userspace over USB networking.
2. Light the AA590 after handover, with a usable brightness range.
3. Touch input through `synaptics_tcm_spi` (`/dev/input/event*`).
4. Wi-Fi/Bluetooth (WCN7860, PCIe0) and the charger (SC8547/SVOOC).
5. Suspend: needs the panel's cold-start sequence, then the rail and reset
   handling above.
6. Fingerprint: `CONFIG_TEE_FP`, a `tee-fp` node on the `uff_jv` trusted app,
   and `/dev/fp_illumination` in the panel driver.
7. Audio: a SIA9177 amplifier driver first; the UCM/topology follows.
