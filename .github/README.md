# linux-perpetua for OnePlus Ace 5 Pro (`hummer`)

Mainline Linux 7.3 port for the **OnePlus Ace 5 Pro (PKR110, codename `hummer`,
Qualcomm SM8750 "sun")**, running the Denial OS userspace on top of the stock
Android GKI boot chain. This fork targets `hummer` only; the other devices in
upstream linux-perpetua are not the focus of this tree.

The kernel is paired with
[phonewave](https://github.com/Dry-Earth/phonewave) for the device services
(camera, modem, audio, fingerprint, boot tail).

## Implemented and verified on hardware

### Boot, display and input
- Boots mainline Linux with a built-in hummer device tree (`fdt-handoff`) from
  the Android boot v4 partition.
- BOE AA590 1264x2780 AMOLED command-mode panel with DSC 1.2; standard kernel
  framebuffer console on the panel.
- Synaptics S3910 TouchComm touchscreen on SPI4 (GENI SPI built in).
- USB peripheral gadget / configfs (ACM, ECM), WCD939x Type-C mux.
- UFS host/PHY and inline crypto bring-up.
- Local fingerprint-area HBM dimming so enrollment/unlock does not light the
  whole panel.

### Charging and power
- Mainline `qcom_battmgr` with the OnePlus SM8750 PMIC GLINK layout.
- SC8517 direct-charge path with conservative limits (6 A cap, cold taper,
  software 8 A trip).
- SPMI ADC5 Gen3, BCL and battery/thermal monitoring built in.

### Cameras
- Four cameras in the stock ID order:
  - `0`: main — Sony IMX906, 4096x3072 10-bit
  - `1`: front — Sony IMX471
  - `2`: ultrawide — Sony IMX355
  - `3`: macro — OmniVision OV02B10, exposed as `2.5` zoom
- Dw9719/GT9772 VCM focus driver; rear flash/torch (`leds-qcom-flash`).
- Software ISP pipeline: black level, linear-CCT AWB, stock-derived CCM/LSC,
  stock `gamma152` 10-bit LUT, DNG tone look, ASF/ANR finish, lens distortion
  correction and multi-frame merged photos.
- Autofocus: fast closed-loop **phase-detection AF** using the main sensor's
  embedded DT 0x30 4096x768 stream captured on RDI1 alongside the main RDI0
  frame, with ROI/tap-to-focus; contrast AF remains as fallback.
- Gyro-driven EIS v1 (crop/shift/roll) for main preview and video.
- Dual-RDI capture support in `camss-csid-980` for the main camera.

### Video
- Qualcomm Iris VIDC hardware video encode/decode (H.264 recording verified;
  HEVC/VP9/AV1 decoding supported by the driver).
- EVA/CVP driver built in for the vision/video pipeline.

### Audio
- WCD939x SoundWire audio and SIA9177 speaker amplifier path.
- Voice-call UCM profile and call audio routing.

### Connectivity and location
- Wi-Fi 7 `ath12k` (WCN7860, firmware from the private boot tail; 5 GHz
  operation verified, EHT/MLO capabilities advertised).
- Bluetooth HCI UART/QCA stack with BlueZ.
- GNSS/GPS with XTRA assistance and fix verification.
- NFC NXP NCI I2C driver.
- IR blaster (`ir-spi`), SPMI haptics.

### Fingerprint and NPU
- JIIOV JV0307 optical fingerprint through `TEE_FP`/OP-TEE.
- Hexagon NPU via FastRPC/QMI helpers and QNN (RIFE interpolation verified);
  EVA/CVP driven through its mainline driver.

### Kernel built-ins
Camera, video, USB, charging, audio, connectivity and FastRPC/remoteproc
drivers are built into the kernel image rather than loaded from the boot
tail, so the camera stack, Iris/EVA video engines, SC8517 charger, NFC, BT,
Wi-Fi, remoteproc/FastRPC, IPA/RMNET and SIPA are present from early boot.
The remaining upstream modules (mostly unrelated subsystems) stay modular.

## Layout

- `devices/hummer/` — device config, DTS and device-specific build setup.
- `devices/hummer/kernel.config` — hummer kernel config fragment.
- `devices/hummer/README.md` — hardware notes and bring-up log.
- `devices/hummer/boot/` — boot image helpers and boot tail inputs.
- `.github/workflows/hummer.yml` — public kernel CI (builds Image, modules,
  DTB and the release folder).

Private device tuning (camera calibration tables) and stock vendor
firmware/TA files are **not** in this repository; trusted builds inject them
from a private source into the boot tail.

## Building

```sh
git clone -b hummer https://github.com/Dry-Earth/ace5pro-hummer-linux.git
cd ace5pro-hummer-linux
ARCH=arm64 LLVM=1 devices/config hummer build-hummer
make -j"$(nproc)" ARCH=arm64 LLVM=1 O=build-hummer \
     LOCALVERSION=-devices1-hummer Image modules dtbs
```

The kernel is `build-hummer/arch/arm64/boot/Image` with the hummer DTB built
in. The release folder is produced by the GitHub Actions workflow
(`hummer.yml`), which also packs the erofs boot tail.

## Flashing

Boot images are Android boot v4 images (96 MiB partition). The phone is
normally kept on slot B with slot A as fallback:

```sh
fastboot flash boot_b boot-hummer.img
fastboot reboot
```

`boot_b` is the Denial slot; never modify the bootloader, `vbmeta`, `dtbo`,
`vendor_boot` or slot A's fallback images. An unlocked bootloader does not
verify the boot partition, so no AVB footer is needed.

## Credits

Based on [linux-perpetua](https://github.com/denialwm/linux-perpetua), part of
the Denial project. Upstream Linux kernel sources remain under their original
licenses (see `COPYING`).
