# NODIC_3v3 — XIAO nRF54LM20A (V2.0) 功耗 DUT

XIAO nRF54LM20A **V2.0**（Seeed）+ Zephyr + PlatformIO + MCUboot 的功耗待测固件。
**目的**：在 m20a 上复现 [`m20b_power_dut`](../m20b_power_dut) 的 MCUboot try/revert 冷启动回滚问题（详见 [`BUGS.md`](BUGS.md)）。

> 思路：**m20a 原始编译**（板级 `seeed-xiao-nrf54lm20a-v2`，variant `xiao_nrf54lm20a@2.0.0/nrf54lm20a/cpuapp`）+ **20b 烧录方法**（`flash.sh`：imgtool ed25519+pure+pad 签名 + nrfutil mcu-manager DFU 上传）。

## 为什么 V2.0 才行

m20a 板级分 V1.0 / V2.0 两个 revision：

| revision | defconfig | MCUboot bootloader | DFU 烧录 |
|----------|-----------|---------------------|----------|
| V1.0 (`seeed-xiao-nrf54lm20a`) | 无 `CONFIG_BOOTLOADER_MCUBOOT` | 无 | 只能 SWD（cmsis-dap/jlink）直烧 |
| **V2.0 (`seeed-xiao-nrf54lm20a-v2`)** | `CONFIG_BOOTLOADER_MCUBOOT=y` | 出厂 `USB_DFU.hex`（24 KiB boot 分区） | nrfutil-mcumgr USB DFU ✅ |

只有 V2.0 自带 MCUboot USB DFU bootloader，才能直接套 20b 的 `flash.sh`。V1.0 要走 DFU 得先用 SWD 烧 bootloader。

## 状态机（2 态切换）

默认 `ST_IDLE`，按 **BTN1 = D0 = P1.00**（PCB SW1）在两态间来回切：

| 状态 | 行为 | 功耗 | LED |
|------|------|------|-----|
| `ST_IDLE` | System ON idle，BLE 关闭，CPU 轮询睡眠 | ~25 µA 基线 | 红 |
| `ST_ADV` | 非连接广播 `M20A_PWR`，100 ms 间隔 | ~1–3 mA | 蓝 |

- 进入状态闪 300 ms（IDLE=红 / ADV=蓝），每 2 s 心跳 30 ms 同色。
- 开机自检 D0 电平：释放正常 → 绿色短闪 1 次；D0 卡死/短路到 GND → 红色快闪 5 次报警。
- 按键 20 ms 轮询去抖（非中断），active-low + 内部上拉。

源码：[`src/main.c`](src/main.c)

## 构建 / 烧录

```bash
# 依赖：PlatformIO + SeeedStudio 平台包（含 Zephyr + MCUboot bootloader 签名 key）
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

签名参数（imgtool，与 m20b 完全一致）：`--key root-ed25519.pem --pure --pad --header-size 0x800 --align 16 --slot-size 0x1BE000`。
key 在 PlatformIO 包内：`~/.platformio/packages/framework-zephyr-nrf54lm20/_pio/bootloader/mcuboot/root-ed25519.pem`。

## m20a V2.0 vs m20b 对照

| 项 | m20a V2.0 | m20b | 一致？ |
|----|-----------|------|--------|
| SoC | nRF54LM20A | nRF54LM20B | 同系列 |
| LED 红/绿/蓝 | P1.22 / P1.24 / P1.23 | P1.22 / P1.24 / P1.23 | ✅ |
| BTN1 = D0 | P1.00 | P1.00 | ✅ |
| B0/BOOT | P0.09 | P0.09 | ✅ |
| PMIC nPM1300 | @0x6b, SDA=P1.18/SCL=P1.17 | 同 | ✅ |
| MCUboot 签名 | ed25519+pure, slot 0x1BE000, hdr 0x800 | 同 | ✅ |
| CDC app PID | **0x8068** | 0x8013 | ❌（VID 均 0x2886，自动识别仍有效） |
| CDC loader PID | **0x0068** | 0x0013 | ❌ |

→ `main.c` / `app.overlay` 与 m20b 完全同构（DT node label 同名，引脚一致），仅 BLE 设备名改为 `M20A_PWR`。

## 关键配置（`zephyr/prj.conf`）

- `CONFIG_BOOTLOADER_MCUBOOT=y` + `CONFIG_FLASH=y` + `FLASH_MAP/STREAM_FLASH/IMG_MANAGER/MCUBOOT_IMG_MANAGER`
  → app 开机调 `boot_write_img_confirmed()` 自确认，防止 MCUboot 第二次 boot 回滚。
- `CONFIG_BT` + `BT_BROADCASTER` + `BT_LL_SW_SPLIT`，设备名 `M20A_PWR`。
- `CONFIG_POWEROFF/HWINFO/CRC/PM_DEVICE/PM_DEVICE_RUNTIME`，nPM1300 PMIC via bit-bang I2C。

## 已知问题

见 [`BUGS.md`](BUGS.md)：电池供电冷启动回滚到出厂固件（27 mA、按键失效）——本 DUT 即用于在 m20a 上复现该问题。

## 硬件

- XIAO nRF54LM20A V2.0：nRF54LM20A SoC + nPM1300 PMIC + 板载 RGB LED + BOOT 按钮(B0=P0.09)。
- PCB BTN1 = XIAO D0 = P1.00（外部按钮，active-low + 内部上拉）。
- MCUboot bootloader：firmware-loader 模式（slot0 app + slot1 USB MCUmgr loader），serial recovery via USB CDC。
