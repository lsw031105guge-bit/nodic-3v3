/*
 * M20B button-sim — XIAO nRF54LM20B
 * ============================================================================
 * 纯按键 + BLE：按 BOOT(SW0 = P0.09) -> press_count++ -> 更新广播 manufacturer
 * data (company 0x2886 Seeed + 按键计数)。L15 observer 收到后中继给 S3。
 *
 * 不含任何功耗演示代码（无 LED active 段、无 k_sem 阻塞 idle、无 debounce
 * drain）。主循环 k_sleep(K_FOREVER) 让 Zephyr 默认 idle hook 进 WFI。
 *
 * app 开机 boot_write_img_confirmed() 自确认，防 MCUboot 第二次 boot revert。
 *
 * ⚠️ button0(P0.09) 同时是 mcuboot-button0：xiao_dfu 模块若在该脚注册了运行时
 *    DFU 回调，长按可能触发 DFU 复位。本 demo 只检测短按下降沿；若冲突改用
 *    BTN1(D0 = P1.00)（参考 m20b_power_dut 的 DT_PATH(zephyr_user),btn1_gpios）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>

#define ADV_INTERVAL_MS    100
#define ADV_INTERVAL_UNITS (ADV_INTERVAL_MS * 1000U / 625U)

/* company id 0x2886 (Seeed) little-endian + 按键计数 little-endian */
static uint8_t mfg_data[4] = { 0x86, 0x28, 0x00, 0x00 };

static const struct gpio_dt_spec boot_btn =
	GPIO_DT_SPEC_GET(DT_NODELABEL(button0), gpios);
static const struct gpio_dt_spec led_b =
	GPIO_DT_SPEC_GET(DT_NODELABEL(blue_led), gpios);

static struct gpio_callback btn_cb_data;
static struct k_work btn_work;
static volatile uint16_t press_count;

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_NO_BREDR),
	BT_DATA(BT_DATA_MANUFACTURER_DATA, mfg_data, sizeof(mfg_data)),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
		sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static const struct bt_le_adv_param adv_param =
	BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_NONE, ADV_INTERVAL_UNITS,
			     ADV_INTERVAL_UNITS, NULL);

static void adv_update_count(void)
{
	/* 按键计数 little-endian 填进 mfg[2..3] */
	mfg_data[2] = (uint8_t)(press_count & 0xFF);
	mfg_data[3] = (uint8_t)((press_count >> 8) & 0xFF);
	int err = bt_le_adv_update_data(ad, ARRAY_SIZE(ad), NULL, 0);
	if (err) {
		printk("[SIM] adv update failed (%d)\n", err);
	}
}

static void btn_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	/* active-low + 上拉：按下 = 逻辑 1。去抖后仍按下才认。 */
	if (gpio_pin_get_dt(&boot_btn) != 1) {
		return;
	}
	press_count++;
	adv_update_count();
	/* 按键反馈：蓝灯短闪 60ms（仅状态指示，非功耗演示）。 */
	gpio_pin_set_dt(&led_b, 1);
	k_msleep(60);
	gpio_pin_set_dt(&led_b, 0);
	printk("[SIM] BOOT pressed, count=%u\n", press_count);
}

static void btn_isr(const struct device *dev, struct gpio_callback *cb,
		    uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);
	k_work_submit(&btn_work);
}

int main(void)
{
	printk("[SIM] M20B btn-sim: BOOT(SW0=P0.09) -> BLE mfg=0x2886+count\n");

	/* 自确认：标 permanent 防 MCUboot 第二次 boot revert（电池冷启动=第二次 boot）。 */
	if (boot_write_img_confirmed()) {
		printk("[SIM] boot_write_img_confirmed FAILED\n");
	} else {
		printk("[SIM] image confirmed (permanent)\n");
	}

	gpio_pin_configure_dt(&led_b, GPIO_OUTPUT_INACTIVE);

	if (!gpio_is_ready_dt(&boot_btn)) {
		printk("[SIM] BOOT gpio not ready\n");
		return 0;
	}
	gpio_pin_configure_dt(&boot_btn, GPIO_INPUT);
	gpio_init_callback(&btn_cb_data, button_pressed, BIT(boot_btn.pin));
	gpio_add_callback(boot_btn.port, &btn_cb_data);
	gpio_pin_interrupt_configure_dt(&boot_btn, GPIO_INT_EDGE_FALLING);
	k_work_init(&btn_work, btn_work_fn);

	/* BLE 常开非连接广播。 */
	int err = bt_enable(NULL);
	if (err) {
		printk("[SIM] bt_enable failed (%d)\n", err);
		return 0;
	}
	err = bt_le_adv_start(&adv_param, ad, ARRAY_SIZE(ad), NULL, 0);
	if (err) {
		printk("[SIM] adv start failed (%d)\n", err);
	}

	while (1) {
		k_sleep(K_FOREVER);
	}
	return 0;
}
