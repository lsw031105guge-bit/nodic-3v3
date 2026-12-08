# NODIC_3v3 U1 — XIAO nRF54LM20B 功耗 DUT

XIAO nRF54LM20B（Seeed）+ Zephyr + PlatformIO + MCUboot 的功耗待测固件。
作为 NODIC_3v3 三从机联动的功耗 DUT，用 INA226（s3 端，10Ω 分流，满量程 ±8 mA）测 BLE 广播电流。

## 状态机（2 态切换）

默认 `ST_IDLE`，按 **BTN1 = D0 = P1.00**（PCB SW1）在两态间来回切：

| 状态 | 行为 | 功耗 | LED |
|------|------|------|-----|
| `ST_IDLE` | System ON idle，BLE 关闭，CPU 轮询睡眠 | ~25 µA 基线 | 红 |
| `ST_ADV` | 非连接广播 `M20B_PWR`，100 ms 间隔 | ~1–3 mA | 蓝 |

- 进入状态闪 300 ms（IDLE=红 / ADV=蓝），每 2 s 心跳 30 ms 同色。
- 开机自检 D0 电平：释放正常 → 绿色短闪 1 次；D0 卡死/短路到 GND → 红色快闪 5 次报警。
- 按键 20 ms 轮询去抖（非中断），active-low + 内部上拉。

源码：[`src/main.c`](src/main.c)

## 构建 / 烧录

```bash
# 依赖：PlatformIO + SeeedStudio 平台包（含 Zephyr + MCUboot bootloader）
pio run                 # 构建
IMGVER=0.0.166 ./flash.sh   # 构建 + imgtool 签名(ed25519+pure+pad) + nrfutil 上传
```

**进 DFU**：按住 B0（板上 BOOT 按钮，P0.09）→ 按一下 RST → 松开 B0。
**烧完**：按一次 RST 启动（不要用 `nrfutil reset`，软重置会杀 USB CDC）。

DFU 上传用 nrfutil mcu-manager serial：
```bash
nrfutil mcu-manager serial image-upload \
  --firmware firmware/firmware.0.0.165.signed.bin \
  --serial-port /dev/cu.usbmodemXXXX --timeout 60
nrfutil mcu-manager serial image-list   # 查 slot 状态
```

签名参数（imgtool）：`--key root-ed25519.pem --pure --pad --header-size 0x800 --align 16 --slot-size 0x1BE000`。
key 在 PlatformIO 包内：`~/.platformio/packages/framework-zephyr-nrf54lm20/_pio/bootloader/mcuboot/root-ed25519.pem`。

## 关键配置（`zephyr/prj.conf`）

- `CONFIG_BOOTLOADER_MCUBOOT=y` + `CONFIG_FLASH=y` + `FLASH_MAP/STREAM_FLASH/IMG_MANAGER/MCUBOOT_IMG_MANAGER`
  → app 开机调 `boot_write_img_confirmed()` 自确认，防止 MCUboot 第二次 boot 回滚。
  （根因：`CONFIG_FLASH` 没开时 `SOC_FLASH_NRF_RRAM`(default y) 被 `if FLASH` gate 掉，flash 驱动链全断。）
- `CONFIG_BT` + `BT_BROADCASTER` + `BT_LL_SW_SPLIT`，设备名 `M20B_PWR`。
- `CONFIG_POWEROFF/HWINFO/CRC/PM_DEVICE/PM_DEVICE_RUNTIME`，nPM1300 PMIC via bit-bang I2C。

## 固件产物

[`firmware/`](firmware/) 目录：
- `firmware.0.0.165.signed.bin` — MCUboot 签名镜像（1.7 MB，pad 到 slot 大小 0x1BE000），可直接 DFU 上传。
- `firmware.0.0.165.unsigned.bin` — 原始 bin（115 KB）。
- `firmware.0.0.165.elf` — 带 debug 符号。

## 已知问题

见 [`BUGS.md`](BUGS.md)：电池供电冷启动回滚到出厂固件（27 mA、按键失效）。

## 硬件

- XIAO nRF54LM20B：nRF54LM20B SoC + nPM1300 PMIC + 板载 RGB LED + BOOT 按钮(B0=P0.09)。
- PCB BTN1 = XIAO D0 = P1.00（外部按钮，active-low + 内部上拉）。
- MCUboot bootloader：SWAP_USING_OFFSET 模式（slot0/slot1 带偏移 swap），serial recovery via USB CDC。
