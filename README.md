# NODIC_3v3 三板功耗测量系统

M20B 功耗被测设备 (DUT) → INA226 测电流 → S3 AMOLED 屏幕显示 µA 级电流；
L15 作 hub：BLE central 控制 52840 RGB LED，并通过 I2C 把链路状态传给 S3。

```
        BLE 广播 "M20B_PWR"            BLE central (GATT RGB)
  M20B ──────────────► (空气, 仅观察)     L15 ──────────► nRF52840 (RGB LED)
 (DUT, µA 级)                                    │
   │                                             │ I2C target 0x42
   └─── INA226 (10Ω 分流, 0.25µA/LSB) ◄──────────┤
              │ 电流                              │ 8 字节状态帧
              └────────────► S3 (ESP32-S3) ◄──────┘
                              AMOLED 显示 µA/mA + 链路状态
```

> INA226 串在 XIAO Console 3V3 轨上、M20B 供电回路里（地址 0x44，由 mfg ID 0x5449 发现）。
> S3 是唯一的 I2C master（D4/D5），直读 INA226 + 读 L15 的 target 状态帧。

## 当前烧录的固件清单（2026-12-08）

| 板 | 目录 | MCU | 框架 | 固件版本 | 板上状态 |
|---|---|---|---|---|---|
| **M20B (U1)** | `m20b_power_dut` | XIAO nRF54LM20B | Zephyr + PIO + MCUboot | **0.0.174** | ✅ 已烧录 |
| **L15 (U3)** | `l15_console_link` | XIAO nRF54L15 | Zephyr + PIO | console_link 纯 hub 版 | ✅ 已烧录 |
| **52840 (U2)** | `nrf52840_rgb` | XIAO nRF52840 | Zephyr + PIO (UF2) | nrf52840_rgb | ✅ 已烧录 |
| **S3 (U5)** | `s3_lit` | XIAO ESP32-S3 AMOLED | ESP-IDF v6.0.2 | s3_lit (120s idle + INA226 10Ω µA) | ✅ 已烧录（结果满意） |

> Zephyr 板除 M20B 用 MCUboot semver 外，L15/52840 无版本号，代码状态即当前目录快照。

## 各板功能

### M20B (U1) — power DUT
按 BTN1(D0=P1.00) 或 BOOT(SW0=P0.09) 在两档间切换：
- **ST_LOW**：BLE 关、主线程 `k_sem_take(K_FOREVER)`、LED 全灭 → System ON idle，~10–12µA
- **ST_HIGH**：1s 间隔非连接广播 "M20B_PWR" → ~20–30µA

开机 `boot_write_img_confirmed()` 自确认防 MCUboot 回滚。开机绿灯闪一次 = 新固件。
切换时闪 80ms LED（LOW=红，HIGH=蓝）。

**关键**：`prj.conf` 关闭了 app 的 USB CDC 栈（`CONFIG_SERIAL/CONSOLE/UART_CONSOLE/USB_DEVICE_STACK/USB_DEVICE_STACK_NEXT/XIAO_DFU_RESET = n`），
消除板级 `BOARD_REQUIRES_SERIAL_BACKEND_CDC_ACM` 强制开启的 ~2mA CDC 持续电流——这是之前 LOW/HIGH 都死在 1.97mA 的根因。
DFU 不受影响：MCUboot bootloader 是独立 child image，自带 USB CDC。

### L15 (U3) — console link hub
1. **I2C target (TWIS22) @ 0x42**：S3 读 8 字节状态帧（BLE 链路状态、颜色、计数器），可写 `[0x01][idx]` 设颜色。
2. **BLE central** → 连 52840 "NODIC_RGB"，写 3 字节 `[r][g][b]`。
3. **PCB BTN2 (D0=P1.04)** 循环切颜色。

纯 hub 版，无 M20B observer（observer 备份在 `src/main.c.observer-20261207.bak`，未使用）。

### 52840 (U2) — RGB peripheral
广播 `RGB_PEER_NAME`（可连接），暴露 RGB service。central 写 `[r][g][b]`，
每通道非零即点亮（板载 RGB LED，GPIO active-low）。断连后自动重启广播。

### S3 (U5) — s3_lit 显示
ESP32-S3，I2C master：
- 直读 **INA226@0x44**（10Ω 分流，`INA_SHUNT_MOHM=10000`，`ua = raw(int16)*2500/10000`，0.25µA/LSB）。
  显示自动换算：`avg >= 1000µA` → mA，否则 µA。
- 读 L15 状态帧，显示 BLE 链路 + RGB 颜色。
- 低功耗页 120s 无操作后回待机欢迎屏（`UI_IDLE_AFTER_MS=120000`）。

## 构建 & 烧录

### M20B (MCUboot DFU)
```bash
cd m20b_power_dut
# 进 DFU：按住 B0(P0.09) → 按 RST → 松开 B0。之后按一次 RST 启动。
IMGVER=0.0.174 ./flash.sh        # 自动检测 VID 0x2886 端口
```
> 版本号必须高于 slot0 当前版本。不要用 `nrfutil reset`（软复位杀 USB CDC）。

### L15 (openocd / CMSIS-DAP)
```bash
cd l15_console_link
pio run -t upload
```

### 52840 (UF2)
```bash
cd nrf52840_rgb
pio run -t upload          # post:uf2_upload.py 自动拖拽 UF2
```

### S3 (ESP-IDF)
> S3 的构建目录必须用 ASCII 路径（中文路径会构建失败）。
```bash
rsync -a --delete --exclude=build --exclude=.git \
  "/path/to/pio_3v3/s3_lit/" "$HOME/nodic_build/pio_3v3/s3_lit/"
source "$HOME/esp/esp-idf/export.sh"
cd "$HOME/nodic_build/pio_3v3/s3_lit"
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash
```
> 改了中文路径下的源后需 `idf.py fullclean` 再 build。

## 关键配置

| 项 | 值 | 说明 |
|---|---|---|
| INA226 分流电阻 | 10Ω (R100 已更换) | `INA_SHUNT_MOHM=10000`，0.25µA/LSB，±8.19mA 满量程 |
| INA226 地址 | 0x44 | 由 mfg ID 0x5449 发现（0x42 是 L15 TWIS，跳过） |
| M20B USB CDC | 关闭 | 消除 ~2mA 持续电流，让 INA226 看到 µA 级 |
| S3 idle 超时 | 120s | 低功耗页 120s 无操作回待机 |
| M20B 自确认 | `boot_write_img_confirmed()` | 防电池冷启动 MCUboot revert 回出厂 27mA 固件 |

## 实测结果

关 USB CDC 后，S3 屏幕显示从 1.97mA 降到 µA 级，LOW/HIGH 两档可见差异（用户确认满意）。

## 目录结构
```
pio_3v3/
├── m20b_power_dut/     # U1 M20B power DUT (Zephyr + MCUboot)
├── l15_console_link/   # U3 L15 console link hub (Zephyr)
├── nrf52840_rgb/       # U2 52840 RGB peripheral (Zephyr, UF2)
├── s3_lit/             # U5 S3 AMOLED display (ESP-IDF)
├── common/             # 共享协议头 (rgb_proto.h, console_proto.h)
├── m20b_btn_sim/       # 备用：M20B 按键模拟广播 (未烧录，兜底用)
└── m20a_power_dut/     # 备用：M20A power DUT
```

## 参考
- Seeed XIAO nRF54LM20 低功耗实测：System ON idle 11.54µA，System OFF 2.5µA。
- 详细烧录/验证流程见各板源码注释。
