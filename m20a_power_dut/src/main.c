/*
 * NODIC_3v3 — XIAO nRF54LM20A (V2.0) power DUT (simplified 2-state toggle)
 * ----------------------------------------------------------------------------
 * 在 m20a 上复现 m20b_power_dut 的 MCUboot try/revert 冷启动回滚问题。
 * 板级 V2.0 自带 MCUboot USB DFU bootloader（与 m20b 同一套签名/槽布局），
 * 烧录走 20b 的 flash.sh（imgtool ed25519+pure+pad + nrfutil mcu-manager）。
 *
 * 默认 ST_IDLE，按 BTN1(D0 = P1.00) 在两个状态间来回切：
 *
 *   ST_IDLE  System ON idle，BLE 关闭，CPU 轮询睡眠。低功耗基线 ~25 µA。
 *   ST_ADV   System ON + 非连接广播 "M20A_PWR"（100ms 间隔）。~1-3 mA，
 *            10Ω 分流满量程 ±8 mA，在量程内，INA226 能测到明显跳变。
 *
 * LED 反馈（无 USB 时也能看状态）：
 *   - 进入状态时闪 300 ms：IDLE=红，ADV=蓝。
 *   - 每 2s 心跳 30 ms 同色，指示当前所处状态。
 *   - 开机自检：D0 正常释放（高/逻辑0）→ 绿色短闪 1 次；
 *     D0 异常低（按键卡死/短路到 GND）→ 红色快闪 5 次 报警。
 *
 * 按键用 20 ms 轮询（非中断），消除中断配置故障点。active-low + 内部上拉：
 * 按下→D0 物理低→gpio_pin_get_dt 返回逻辑 1。
 *
 * 硬件对照（m20a V2.0 vs m20b，引脚完全一致）：
 *   LED  红=P1.22  绿=P1.24  蓝=P1.23（active-low，DT node label red/green/blue_led）
 *   BTN1= D0 = P1.00（PCB SW1，active-low + 内部上拉）
 *   B0/BOOT = P0.09（进 DFU：按住 B0 → 按一下 RST → 松开 B0）
 *   PMIC nPM1300 @0x6b，bit-bang I2C：SDA=P1.18 / SCL=P1.17
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/bluetooth/bluetooth.h>

#define ADV_INTERVAL_MS    100
#define ADV_INTERVAL_UNITS (ADV_INTERVAL_MS * 1000 / 625)
#define POLL_MS            20
#define DEBOUNCE_SAMPLES   2          /* 2 × 20 ms = 40 ms 稳定才认 */
#define FLASH_MS           300
#define HEARTBEAT_MS       30
#define HEARTBEAT_PERIOD_MS 2000

enum dut_state { ST_IDLE, ST_ADV };

static const char *const state_name[] = { "IDLE", "ADV" };

static const struct gpio_dt_spec btn1 =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), btn1_gpios);
static const struct gpio_dt_spec led_r = GPIO_DT_SPEC_GET(DT_NODELABEL(red_led), gpios);
static const struct gpio_dt_spec led_g = GPIO_DT_SPEC_GET(DT_NODELABEL(green_led), gpios);
static const struct gpio_dt_spec led_b = GPIO_DT_SPEC_GET(DT_NODELABEL(blue_led), gpios);

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_NO_BREDR),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
		sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static const struct bt_le_adv_param adv_param =
	BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_NONE, ADV_INTERVAL_UNITS,
			     ADV_INTERVAL_UNITS, NULL);

static enum dut_state state = ST_IDLE;
static bool bt_ready;
static struct k_work_delayable heartbeat_work;

static const struct gpio_dt_spec *state_led(enum dut_state s)
{
	return s == ST_IDLE ? &led_r : &led_b;
}

static void led_on(const struct gpio_dt_spec *led, uint32_t ms)
{
	gpio_pin_set_dt(led, 1);
	k_msleep(ms);
	gpio_pin_set_dt(led, 0);
}

static int adv_start(void)
{
	int err;

	if (!bt_ready) {
		err = bt_enable(NULL);
		if (err) {
			printk("[DUT] bt_enable failed (%d)\n", err);
			return err;
		}
		bt_ready = true;
	}
	err = bt_le_adv_start(&adv_param, ad, ARRAY_SIZE(ad), NULL, 0);
	if (err) {
		printk("[DUT] adv start failed (%d)\n", err);
	}
	return err;
}

static void set_state(enum dut_state next)
{
	state = next;
	printk("[DUT] t=%u ms state=%s\n", k_uptime_get_32(), state_name[next]);

	if (next == ST_IDLE) {
		if (bt_ready) {
			bt_le_adv_stop();
		}
	} else {
		adv_start();
	}
	led_on(state_led(next), FLASH_MS);
}

static void heartbeat_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	led_on(state_led(state), HEARTBEAT_MS);
	k_work_reschedule(&heartbeat_work, K_MSEC(HEARTBEAT_PERIOD_MS));
}

int main(void)
{
	printk("[DUT] M20A power DUT (2-state): IDLE <-> ADV, BTN1=D0 (poll)\n");

	/* 自确认：把当前 primary 镜像标 permanent，防止 MCUboot 第二次 boot revert。
	 * 电池开关循环 = 冷启动 = 第二次 boot，不确认就会回滚到出厂固件（27mA、按键失效）。 */
	if (boot_write_img_confirmed()) {
		printk("[DUT] boot_write_img_confirmed FAILED\n");
	} else {
		printk("[DUT] image confirmed (permanent)\n");
	}

	gpio_pin_configure_dt(&led_r, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&led_g, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&led_b, GPIO_OUTPUT_INACTIVE);

	if (!gpio_is_ready_dt(&btn1)) {
		printk("[DUT] BTN1 gpio not ready\n");
		led_on(&led_r, 1000);
		return 0;
	}
	gpio_pin_configure_dt(&btn1, GPIO_INPUT);

	/* 开机自检 D0 电平。active-low：释放=逻辑0，按下/短路到GND=逻辑1。 */
	int boot_lvl = gpio_pin_get_dt(&btn1);
	printk("[DUT] boot btn1 logical=%d (0=released ok, 1=pressed/stuck)\n", boot_lvl);
	if (boot_lvl == 1) {
		/* D0 在开机时就低 —— 按键卡死或短路到 GND，按键不会触发。 */
		for (int i = 0; i < 5; i++) {
			led_on(&led_r, 80);
			k_msleep(80);
		}
	} else {
		led_on(&led_g, 100);
	}

	set_state(ST_IDLE);

	k_work_init_delayable(&heartbeat_work, heartbeat_fn);
	k_work_reschedule(&heartbeat_work, K_MSEC(HEARTBEAT_PERIOD_MS));

	/* 轮询按键：去抖 + 边沿检测。 */
	int stable = gpio_pin_get_dt(&btn1);
	int stable_count = 0;
	bool handled = false;

	while (1) {
		int cur = gpio_pin_get_dt(&btn1);

		if (cur == stable) {
			stable_count++;
		} else {
			stable = cur;
			stable_count = 0;
		}

		/* pressed = 逻辑 1（active-low 按下） */
		if (stable == 1 && stable_count >= DEBOUNCE_SAMPLES && !handled) {
			set_state(state == ST_IDLE ? ST_ADV : ST_IDLE);
			handled = true;
		}
		if (stable == 0) {
			handled = false;
		}

		k_msleep(POLL_MS);
	}
	return 0;
}
