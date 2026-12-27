# OnePlus Ace 5 Pro (`hummer`) 的 linux-perpetua 内核

这是面向 **OnePlus Ace 5 Pro（PKR110，代号 `hummer`，高通 SM8750 "sun"）** 的主线 Linux 7.3 移植分支，运行 Denial OS 用户态，沿用原厂 Android GKI 启动链。本分支只维护 `hummer`，不是上游 linux-perpetua 的多设备通用分支。

配合 [phonewave](https://github.com/Dry-Earth/phonewave) 提供设备服务（相机、调制解调器、音频、指纹、boot tail 等）。

## 已实现并经真机验证的功能

### 启动、显示与输入
- 主线内核通过内置 hummer 设备树（`fdt-handoff`）从 Android boot v4 分区启动。
- BOE AA590 1264×2780 AMOLED 命令模式屏幕，DSC 1.2；标准内核 framebuffer console 直接输出到屏幕。
- Synaptics S3910 TouchComm 触摸屏（SPI4，GENI SPI 已内置）。
- USB 外设 gadget / configfs：ACM 串口 + RNDIS USB 网卡（Windows 识别为 Remote NDIS，手机 `10.77.71.2/30`、电脑 `10.77.71.1`，可直接 SSH），兼容 ECM；WCD939x Type-C mux。
- UFS host/PHY 与 inline crypto 已打通。
- 指纹区域局部 HBM 提亮：指纹录入/解锁只点亮指纹区域，不亮整块屏幕。

### 充电与电源
- 主线 `qcom_battmgr`，适配 OnePlus SM8750 的 PMIC GLINK 布局。
- SC8517 直充路径，采用保守策略（6 A 上限、低温 taper、8 A 软件跳闸）。
- SPMI ADC5 Gen3、BCL 电池/热管理全部内置。

### 相机
- 四颗摄像头，ID 顺序与原厂一致：
  - `0`：主摄 — Sony IMX906，4096×3072 10-bit
  - `1`：前摄 — Sony IMX471
  - `2`：超广角 — Sony IMX355
  - `3`：微距 — OmniVision OV02B10，按 `2.5` 倍焦段暴露
- DW9719 / GT9772 对焦马达驱动；后置闪光灯/手电筒（`leds-qcom-flash`）。
- 软件 ISP 管线：黑电平、线性 CCT AWB、原厂风格 CCM/LSC、原厂 10-bit `gamma152` LUT、DNG 色调 look、ASF/ANR 降噪锐化、镜头畸变校正与多帧合成拍照。
- 自动对焦：
  - 基于主摄 embedded DT 0x30（4096×768）流的**软件 PDAF 相位对焦**：RDI0 抓主帧的同时由 RDI1 抓相位流，在点击 ROI 窗口内计算相位差并闭环驱动 AK7316 马达；
  - 对比度 AF 保留作为回退。
- 主摄预览/视频的陀螺仪 EIS v1（crop + shift + roll 防抖）。
- `camss-csid-980` 增加双 RDI 同时抓流支持，用于主摄 PDAF 相位流。

### 视频
- Qualcomm Iris VIDC 硬件视频编解码（H.264 录制已实测；驱动支持 HEVC/VP9/AV1 解码）。
- EVA / CVP 视觉与视频驱动已内置。

### 音频
- WCD939x SoundWire 音频与 SIA9177 扬声器功放链路。
- 语音通话 UCM 配置与通话音频路由。

### 连接与定位
- Wi-Fi 7 `ath12k`（WCN7860，固件来自私有 boot tail；5 GHz 实测可用，EHT/MLO 能力正常上报）。
- 蓝牙 HCI UART/QCA 协议栈（BlueZ）。
- GNSS/GPS，支持 XTRA 辅助定位并已实测定位。
- NFC NXP NCI I2C 驱动。
- 红外发射（`ir-spi`）、SPMI 触觉反馈。

### 指纹与 NPU
- JIIOV JV0307 光学指纹，走 `TEE_FP` / OP-TEE。
- Hexagon NPU：通过 FastRPC / QMI helpers 与 QNN 使用（RIFE 插帧已实测）；EVA/CVP 由主线驱动控制。

### 内核内置（built-in）
相机、视频、USB、充电、音频、连接以及 FastRPC/remoteproc 驱动都直接编进 kernel Image，不再依赖 boot tail 里的模块加载：相机整套、Iris/EVA/Venus 视频引擎、SC8517 充电、NFC、蓝牙、Wi-Fi、remoteproc/FastRPC、IPA/RMNET、SIPA 都在启动早期就存在。其余与设备无关的上游子系统仍按原配置保留模块。

## 仓库结构

- `devices/hummer/` — 设备配置、DTS 与设备构建脚本。
- `devices/hummer/kernel.config` — hummer 内核配置 fragment。
- `devices/hummer/README.md` — 硬件说明与移植记录。
- `devices/hummer/boot/` — boot 镜像辅助脚本与 boot tail 输入。
- `.github/workflows/hummer.yml` — 公共内核 CI（构建 Image、modules、DTB 和 release 目录）。

私有设备调校数据（相机校准表）和原厂 vendor firmware/TA **不在本仓库中**，由可信构建在打包 boot tail 时从私有来源注入。

## 构建

```sh
git clone -b hummer https://github.com/Dry-Earth/ace5pro-hummer-linux.git
cd ace5pro-hummer-linux
ARCH=arm64 LLVM=1 devices/config hummer build-hummer
make -j"$(nproc)" ARCH=arm64 LLVM=1 O=build-hummer \
     LOCALVERSION=-devices1-hummer Image modules dtbs
```

内核镜像在 `build-hummer/arch/arm64/boot/Image`，hummer DTB 已内置。release 目录由 GitHub Actions workflow（`hummer.yml`）生成，并负责打包 erofs boot tail。

## 刷机

boot 镜像是 Android boot v4（96 MiB 分区）。手机平时保持在 slot B，slot A 作为回退：

```sh
fastboot flash boot_b boot-hummer.img
fastboot reboot
```

`boot_b` 是 Denial 使用的槽位；不要改 bootloader、`vbmeta`、`dtbo`、`vendor_boot` 或 slot A 的回退镜像。解锁的 bootloader 不校验 boot 分区，因此不需要 AVB footer。

## 致谢

基于 [linux-perpetua](https://github.com/denialwm/linux-perpetua)（Denial 项目的一部分）；上游 Linux 内核源码遵循各自原始许可证（见 `COPYING`）。
