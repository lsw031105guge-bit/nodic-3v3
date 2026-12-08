# m20b_btn_sim — XIAO nRF54LM20B 按键链路模拟 (M20B 端)

NODIC_3v3 按键链路 `M20B →(BLE)→ L15 →(I2C)→ S3` 的 **M20B 端**演示固件。

## 行为

```
上电
 ├─ boot_write_img_confirmed() 自确认 (防 MCUboot 回滚)
 ├─ BLE 常开非连接广播 "M20B_BTN"，100ms 间隔
 │   manufacturer data = [0x86, 0x28, count_lo, count_hi]
 │                       (company 0x2886 Seeed LE + 按键计数 LE)
 └─ 主循环 k_sleep(K_FOREVER)   (Zephyr idle → WFI)

按 BOOT(SW0 = P0.09)
 ├─ GPIO 下降沿中断 -> btn_work (workqueue 线程)
 ├─ press_count++, bt_le_adv_update_data() 更新广播 mfg
 ├─ 蓝灯短闪 60ms (按键反馈，非功耗演示)
 └─ 回到 idle
```

纯按键 + 蓝牙，无功耗代码（无 LED active 段 / 无 k_sem 阻塞 idle / 无 debounce drain）。

开机即 `boot_write_img_confirmed()` 自确认，防止 MCUboot 第二次 boot revert
（电池冷启动 = 第二次 boot，不确认会回滚到出厂固件）。

## 烧录

MCUboot DFU（与 m20b_power_dut 同流程）：

```bash
./flash.sh                       # IMGVER 默认 0.0.170 (> 当前 primary 0.0.165)
# 或 PORT=/dev/cu.usbmodem1201 IMGVER=0.0.171 ./flash.sh
```

进 DFU 模式：**按住 B0(P0.09) → 按 RST → 松开 B0**。
上传完按一次 RST 启动新固件（不要用 nrfutil soft reset，会杀 CDC）。

## 文件

| 文件 | 说明 |
|------|------|
| `platformio.ini` | board=seeed-xiao-nrf54lm20b, Zephyr |
| `zephyr/prj.conf` | BT broadcaster + FLASH 自确认链 |
| `zephyr/app.overlay` | sw BLE controller on &radio |
| `zephyr/CMakeLists.txt` | overlay + glob src |
| `src/main.c` | 按键中断 + BLE mfg 广播 + 自确认 |
| `flash.sh` | build + imgtool sign + nrfutil upload |

## 已知风险

- **button0(P0.09) = mcuboot-button0**：xiao_dfu 模块若在该脚注册了运行时 DFU
  回调，长按可能触发 DFU 复位。本 demo 只检测短按下降沿；若与 DFU 冲突，改用
  BTN1(D0 = P1.00)（参考 `m20b_power_dut` 的 `DT_PATH(zephyr_user),btn1_gpios`）。

## 相关

- `../m20b_power_dut/` — M20B 功耗 DUT（2 态 IDLE↔ADV，BTN1=D0 轮询），含
  `BUGS.md` 记录电池供电冷启动回滚问题与自确认修复。
- 下游：L15(I2C target@0x42, observer 收 BLE mfg) → S3(收到按键 blink + 休眠)。
