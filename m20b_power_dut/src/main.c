/*
 * NODIC_3v3 U1 — XIAO nRF54LM20B power DUT (µA 级两档)
 * ----------------------------------------------------------------------------
 * 目标：INA226(10Ω 分流, 0.25 µA/LSB) 在 S3 上看到两档稳定的 µA 级电流，
 * 按键在两档间切换。
 *
 *   ST_LOW   BLE 关闭，主线程阻塞在 k_sem_take(K_FOREVER)，无轮询、无心跳，
 *            LED 全灭 → System ON idle，期望 ~10–12 µA（Seeed 实测 11.54 µA）。
 *   ST_HIGH  在 LOW 基础上加 1 s 间隔非连接广播 "M20B_PWR"，CPU 仍然睡眠，
 *            广播由 controller 自主完成 → 期望 ~20–30 µA 平均值。
 *            （若实测偏高/偏低，改 HIGH_ADV_INTERVAL_MS：间隔越长电流越低。）
 *
 * 按键（任意一个都可切换，中断唤醒，不轮询）：
 *   - BTN1 = XIAO D0 = P1.00（PCB 按键，按下接 GND，内部上拉）
 *   - BOOT = SW0 = P0.09
 *
 * LED：只在切换时闪 80 ms 指示新状态（LOW=红，HIGH=蓝），之后全灭，
 * 不影响稳态测量。开机绿灯闪一次表示自己的固件在跑（不是出厂固件）。
 *
 * 开机 boot_write_img_confirmed() 自确认，防止电池冷启动被 MCUboot revert
 * 回出厂固件（出厂固件 ~27 mA，这就是之前读到 mA 的主因）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/bluetooth/bluetooth.h>

#define HIGH_ADV_INTERVAL_MS 1000
#define ADV_UNITS            (HIGH_ADV_INTERVAL_MS * 1000 / 625)
#define DEBOUNCE_MS          40
#define FLASH_MS             80

enum dut_state { ST_LOW, ST_HIGH };

static const struct gpio_dt_spec btn1 =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), btn1_gpios);
static const struct gpio_dt_spec btn_boot =
	GPIO_DT_SPEC_GET(DT_NODELABEL(button0), gpios);
static const struct gpio_dt_spec led_r = GPIO_DT_SPEC_GET(DT_NODELABEL(red_led), gpios);
static const struct gpio_dt_spec led_g = GPIO_DT_SPEC_GET(DT_NODELABEL(green_led), gpios);
static const struct gpio_dt_spec led_b = GPIO_DT_SPEC_GET(DT_NODELABEL(blue_led), gpios);

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_NO_BREDR),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
		sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static const struct bt_le_adv_param adv_param =
	BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_NONE, ADV_UNITS, ADV_UNITS, NULL);

static K_SEM_DEFINE(btn_sem, 0, 1);
static struct gpio_callback btn1_cb, boot_cb;
static enum dut_state state = ST_LOW;
static bool bt_ready;

static void flash(const struct gpio_dt_spec *led, uint32_t ms)
{
	gpio_pin_set_dt(led, 1);
	k_msleep(ms);
	gpio_pin_set_dt(led, 0);
}

static void btn_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);
	k_sem_give(&btn_sem);
}

static bool any_pressed(void)
{
	return gpio_pin_get_dt(&btn1) == 1 || gpio_pin_get_dt(&btn_boot) == 1;
}

static void btn_setup(const struct gpio_dt_spec *b, struct gpio_callback *cb)
{
	if (!gpio_is_ready_dt(b)) {
		printk("[DUT] button gpio not ready\n");
		return;
	}
	gpio_pin_configure_dt(b, GPIO_INPUT);
	gpio_init_callback(cb, btn_isr, BIT(b->pin));
	gpio_add_callback_dt(b, cb);
	gpio_pin_interrupt_configure_dt(b, GPIO_INT_EDGE_TO_ACTIVE);
}

static void set_state(enum dut_state next)
{
	int err = 0;

	state = next;
	if (next == ST_HIGH) {
		if (!bt_ready) {
			err = bt_enable(NULL);
			bt_ready = (err == 0);
		}
		if (bt_ready) {
			err = bt_le_adv_start(&adv_param, ad, ARRAY_SIZE(ad), NULL, 0);
		}
	} else if (bt_ready) {
		err = bt_le_adv_stop();
	}
	printk("[DUT] t=%u ms state=%s err=%d\n", k_uptime_get_32(),
	       next == ST_HIGH ? "HIGH(adv 1s)" : "LOW(idle)", err);
	flash(next == ST_HIGH ? &led_b : &led_r, FLASH_MS);
}

int main(void)
{
	printk("[DUT] M20B power DUT: LOW(idle) <-> HIGH(adv %d ms), BTN1/BOOT\n",
	       HIGH_ADV_INTERVAL_MS);

	if (boot_write_img_confirmed()) {
		printk("[DUT] boot_write_img_confirmed FAILED\n");
	} else {
		printk("[DUT] image confirmed (permanent)\n");
	}

	gpio_pin_configure_dt(&led_r, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&led_g, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&led_b, GPIO_OUTPUT_INACTIVE);
	flash(&led_g, 200);

	btn_setup(&btn1, &btn1_cb);
	btn_setup(&btn_boot, &boot_cb);

	set_state(ST_LOW);

	while (1) {
		k_sem_take(&btn_sem, K_FOREVER);   /* CPU 在这里睡到按键中断 */
		k_msleep(DEBOUNCE_MS);
		if (any_pressed()) {
			set_state(state == ST_LOW ? ST_HIGH : ST_LOW);
			while (any_pressed()) {        /* 只在按住期间短轮询等释放 */
				k_msleep(20);
			}
			k_msleep(DEBOUNCE_MS);
		}
		k_sem_reset(&btn_sem);             /* 丢弃抖动产生的多余中断 */
	}
	return 0;
}
