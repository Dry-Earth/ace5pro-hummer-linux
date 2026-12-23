# OnePlus Ace 5 Pro（hummer / PKR110）Linux 内核

[![CI](https://github.com/Dry-Earth/ace5pro-hummer-linux/actions/workflows/hummer.yml/badge.svg?branch=hummer)](https://github.com/Dry-Earth/ace5pro-hummer-linux/actions/workflows/hummer.yml)

本仓库是 [linux-perpetua](https://github.com/denialwm/linux-perpetua)（`perpetua/v7.3` 分支，Linux **7.3.10**）的 fork，面向 **OnePlus Ace 5 Pro（代号 hummer，型号 PKR110，高通 SM8750 / sunp）** 的内核移植，用于在 B 槽启动 [Denial OS](https://github.com/denialwm) 并驱动原厂硬件。

- 分支：`hummer`（本地工作分支 `hummer-v7.3.10`）
- 用户态服务与设备配置在同作者的 [phonewave](https://github.com/Dry-Earth/phonewave) fork
- 设备详细 bring-up 记录见 [`devices/hummer/README.md`](devices/hummer/README.md)

## 当前支持情况

| 模块 | 状态 | 说明 |
|---|---|---|
| 启动 | ✅ | 仅 B 槽（`boot_b` + `init_boot_b` + `userdata`），bootloader fastboot 刷写 |
| 显示 / 触控 | ✅ | BOE AA590 1264×2780 AMOLED（command mode + DSC 1.2）、Synaptics S3910；`CONFIG_FRAMEBUFFER_CONSOLE=y`，开机可见内核日志 |
| GPU | ✅ | Adreno（`gen80000_*` 微码，zap shader 来自原厂 `modem_b`） |
| 音频 | ✅ | WCD939x + 双 SIA9177 功放，UCM / 拓扑在 phonewave tail |
| Wi-Fi / 蓝牙 | ✅ | ath12k Peach（WCN7861）2.4G/5G；蓝牙 Peri/TMEL 流程完整，hci0 可用；5GHz HE+TKIP 混合 AP 掉线可用 `proto=RSN` 规避 |
| USB | ✅ | gadget 串口 / SSH；PD/角色切换依赖 UCSI/pmic-glink |
| 传感器 | 部分 | ADSP + hexagonrpcd + steinerd：加速度/陀螺/磁力/接近（tcs3720）正常；**环境光 `ambient_light` 缺失**（待查配置/registry） |
| 相机 | 部分 | 四摄 raw/预览/拍照通过 braun（IMX906 主摄 + DW9719 对焦、IMX355 超广、IMX471 前摄、OV02B10 微距）；**色彩 tuning（locus/CCM/阴影）未接入**，显示 `untuned` |
| NFC | 部分 | NXP SN220T，`nfctool` polling 可用，未实测读卡 |
| 充电 | 部分 | SC8517 SuperVOOC + BQ28Z610 电量计 + `qcom_battmgr`；5V/2A 正常；**SuperVOOC 100W 温控/电流表尚未对齐原厂 project 24811**，需墙上快充头实测 |
| Modem / 蜂窝 | ✅（无 SIM 环境） | dmail + rmtfs/tqftpserv + IPA；`reboot` 前通过 notifier 停 Modem，热重启后 Modem 正常启动；**IMEI 仍显示 missing**，EFS 待查 |
| GNSS | ✅ | Location1（PDS v2），dmail 修复开机 LOC 服务晚注册竞态；定位会话启动/引擎请求时自动加载 `/var/lib/dmail/xtra.bin`（XTRA 自动注入），实测 3 秒内定位 |
| 指纹 | 进行中 | qcomtee (`/dev/tee0`) + `/dev/tee_fp` + `/dev/fp_illumination` + fprintd/libfprint 栈已接入；tail 里暂用 roadstr 的 JIIOV TA，正在换用原厂 `modem_b` 的 `fingerpr.*` TA 并适配 persist 校准路径 |
| 热点 | ✅ | NetworkManager `HummerAP`（WPA2，10.42.0.1/24），未自动启用 |
| 休眠 / 相机调优 / 等 | 待办 | s2idle、相机 tuning、指纹、ALS、SuperVOOC、IMEI/EFS |

## 构建

依赖 clang/LLVM、GNU make、flex/bison、bc、libssl、dwarves 等内核构建环境。

```sh
export ARCH=arm64 LLVM=1
devices/config hummer ../build-hummer
make -C ../build-hummer -j"$(nproc)" Image modules dtbs
```

GitHub Actions 工作流 `.github/workflows/hummer.yml` 在 `hummer` 分支推送时自动执行同样的构建，并上传产物：

- `devices-1-hummer/artifacts/Image`、`hummer.dtb`、`kernel.config`、`System.map`
- `tail.erofs`（内核模块、Wi-Fi/蓝牙等固件与 phonewave 设备配置，打进 boot 镜像尾部）

## 打包与刷机

内核镜像由 `Image` + `tail.erofs` 组成 boot v4 镜像；一般流程是用原厂 `boot.img` 作模板重新打包（不重签 AVB，解锁 bootloader 不校验），再通过 bootloader fastboot 刷入 `boot_b`：

```sh
# 使用原厂 boot.img 作为头模板，替换 kernel 并附加 tail.erofs
node pack-boot.mjs boot boot.img Image boot-hummer.img --tail tail.erofs
fastboot flash boot_b boot-hummer.img
fastboot reboot
```

注意事项：

- **只刷 `boot_b`**，不要动 GPT、不要 `set_active` 切槽（A 槽保留作为回退）。
- `modem_b` 必须使用与本机匹配的原厂原始固件（测试过的 `Pakala.LA.1.0.r1-01218-STD.PROD-1`）；刷入 C.15 等不匹配的 modem 固件会导致 Modem 无法启动。ADSP/CDSP 固件从 `modem_b` 的 `image/` 通过 `stock-firmware` 只读挂载。
- 重启/关机前内核会通过 `qcom_q6v5_pas` 的 reboot notifier 停止 Modem，避免热重启后 Modem 不再发 SMP2P ready 导致启动超时。
- 用户态（fbcon 之外的 Denial、dmail、braun、hexagonrpcd、指纹等）配置在 phonewave 仓库的 `devices/hummer/` 与 `services/` 中，随 `tail.erofs` 一起打包。

## 目录结构

- `arch/arm64/boot/dts/qcom/sm8750-oneplus-hummer*.dts`：设备树（含 hummer 外设节点）
- `devices/hummer/`：设备描述、`kernel.config`、构建/刷机说明
- `drivers/`：linux-perpetua 及 hummer 移植相关驱动（显示面板 AA590、触控 S3910、充电 SC8517、感知/电源等）
- `.github/workflows/hummer.yml`：CI 构建

## 许可

内核代码遵循 GPL-2.0（见 `COPYING`）；从原厂固件/驱动移植的代码保留其原始版权与许可声明。
