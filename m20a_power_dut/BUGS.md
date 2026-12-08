# 已知问题：电池供电冷启动回滚到出厂固件（m20a 复现）

> 本文件镜像 [`m20b_power_dut/BUGS.md`](../m20b_power_dut/BUGS.md)，用于在 m20a V2.0 上复现同一问题。
> m20a V2.0 与 m20b 共用同一 MCUboot 签名参数 / 槽布局 / ed25519 key，回滚机制应一致。

## 症状（预期同 m20b）

- **USB 供电**：我的固件（0.0.16x）正常运行——按 BTN1 红/蓝灯切换，功耗 ~2 mA。
- USB 拔掉（电池已在背面供电，**无重启**）：仍是我的固件，按键正常。
- **电池开关关 → 再开**（= 冷启动）：一开始 200+ mA，降到 **27 mA 平稳**，按键**完全不动**。
- 直觉：两种供电方式像走两套完全不同的代码。

## 主诊断（强证据）：MCUboot try/revert

DFU 里 `nrfutil mcu-manager serial image-list` 实测（m20b 已抓到，m20a 待复现）：

```
slot 0: version 0.0.16x  confirmed=true  active=FALSE   ← 我的固件
slot 1: version 0.0.0    confirmed=false active=TRUE    ← 出厂固件
```

冷启动跑的是 **slot1 出厂固件（0.0.0）**，不是我的。回滚确实发生了。

### 根因链

1. `nrfutil image-upload` 上传时会**重写 slot 的 trailer，丢掉 imgtool `--confirm` 标的 permanent** → 镜像进 test/pending 态。
2. boot#1：MCUboot swap 进 primary（test 态）→ 跑我的固件。
3. boot#2：test 态未确认 → **revert 回出厂固件**。
4. USB 拔插不触发重启（热运行，固件不变）→ 灵；
   电池开关循环 = 冷启动 = 第二次 boot = 回滚 → 不灵。

### 失败的修复尝试

- **imgtool `--confirm`（文件级 trailer）**：被 nrfutil 上传覆盖，无效。
- **`nrfutil image-confirm --hash`（非 primary 镜像）**：返回 `MGMT_ERR_ENOTSUP (8)`，bootloader 只能 confirm 当前 active primary。

## 修复路线（进行中，未最终验证）

### app 自确认（0.0.165，已构建）

`main()` 开头调 `boot_write_img_confirmed()` 把自己标 permanent：

```c
#include <zephyr/dfu/mcuboot.h>
...
if (boot_write_img_confirmed()) {
    printk("[DUT] boot_write_img_confirmed FAILED\n");
} else {
    printk("[DUT] image confirmed (permanent)\n");
}
```

**卡点根因（已破）**：`boot_write_img_confirmed()` 一直 `undefined reference`，因为：

```
CONFIG_FLASH 没开
  → SOC_FLASH_NRF_RRAM (default y) 被 drivers/flash/Kconfig 的 `if FLASH` gate 掉
  → FLASH_HAS_DRIVER_ENABLED = n
  → FLASH_MAP = n  (依赖 FLASH_HAS_DRIVER_ENABLED)
  → IMG_MANAGER / MCUBOOT_IMG_MANAGER = n
  → boot_write_img_confirmed() 不编译
```

修法：`zephyr/prj.conf` 加 `CONFIG_FLASH=y`（+ FLASH_MAP/STREAM_FLASH/IMG_MANAGER/MCUBOOT_IMG_MANAGER）。

### 验证 checklist（m20a，待做）

- [ ] DFU 上传 0.0.165（B0+RST 进 DFU）
- [ ] 按一次 RST → boot#1 → 串口/CDC 看到 `[DUT] image confirmed (permanent)`
- [ ] 再按一次 RST → boot#2 → 仍是 0.0.165（image-list: 我的固件 active=true, 不回滚）
- [ ] **电池开关关→开 冷启动** → 仍是我的固件（红/蓝 LED 切换 + ~2 mA，不是 27 mA）
- [ ] **对比 m20b**：同一版本/同一签名参数下，m20a 是否同样回滚？若 m20a 不回滚而 m20b 回滚 → 排除"纯 MCUboot 机制"，指向 SoC/PMIC 供电差异。

## 用户保留的怀疑（待查，未排除）

不完全认同纯 MCUboot 解释，怀疑**供电**角度：

- 电池上电瞬间电压/时序是否让 MCUboot 走不同分支？
- nPM1300 PMIC 在电池 vs USB 下 VBUS 状态不同，是否影响启动路径？
- 27 mA 是出厂固件（0.0.0）的什么状态？（出厂固件行为未细查）
- **决定性证据**：电池冷启动时抓 MCUboot boot 日志（串口/CDC），确认到底跑了哪个 slot。

## 关键操作事实（m20a V2.0）

- **DFU 进入**：按住 B0（P0.09，标 BOOT）→ 按一下 RST → 松开 B0。单独按 RST = 普通重启（test 态时会触发 boot#2 回滚，危险）。
- **CDC PID 区分**（m20a V2.0）：
  - `0x8068`（product "XIAO_NRF54LM20A"）= 我的固件 / app 模式
  - `0x0068` = 出厂固件 **或** DFU 模式（均无 PID override）
  - DFU 不打 console（`UART_CONSOLE=n`）；我的固件打 `[xiao_dfu]` + `[DUT]`。
- 软重置（`nrfutil reset`）会杀掉 CDC；mcumgr 只在 DFU 模式响应 image-list/upload。
- MCUboot 模式：firmware-loader（slot0 app + slot1 USB MCUmgr loader），ed25519 + pure。
- slot 大小 `0x1BE000`，header `0x800`，align `16`，签名 ed25519 + pure。
