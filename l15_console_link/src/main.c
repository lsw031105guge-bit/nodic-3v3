/*
 * NODIC_3v3 U3 — XIAO nRF54L15 console link
 * ----------------------------------------------------------------------------
 * Variant of l15_power_hub for use with the XIAO Console AMOLED plugged into
 * U5/J3. The console's XIAO ESP32-S3 is the only I2C master on D4/D5: it
 * reads the INA226 itself. This board no longer touches the INA226.
 *
 * 1. I2C TARGET (TWIS22) at CONFIG_APP_CONSOLE_ADDR, protocol in
 *    common/console_proto.h: the S3 reads an 8-byte status frame (BLE link
 *    state, colour, counters) and may write [0x01][idx] to set a colour.
 *
 * 2. BLE central -> XIAO nRF52840 "NODIC_RGB" (unchanged from the hub).
 *
 * 3. PCB BTN2 (D0 = P1.04) cycles the colour, as before.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <string.h>

#include "rgb_proto.h"
#include "console_proto.h"

/* State published to the console. Single bytes, written from the system
 * workqueue / BT callbacks and read from the TWIS ISR.
 */
static volatile uint8_t link = CON_LINK_OFF;
static volatile uint8_t press_count;
static volatile uint8_t send_count;
static volatile uint8_t last_send = CON_SEND_NONE;

/* ------------------------------------------------------------- colours/LED */

struct colour {
	const char *name;
	uint8_t rgb[RGB_FRAME_LEN];
};

static const struct colour colours[] = {
	{ "off",     { 0x00, 0x00, 0x00 } },
	{ "red",     { 0xff, 0x00, 0x00 } },
	{ "green",   { 0x00, 0xff, 0x00 } },
	{ "blue",    { 0x00, 0x00, 0xff } },
	{ "yellow",  { 0xff, 0xff, 0x00 } },
	{ "cyan",    { 0x00, 0xff, 0xff } },
	{ "magenta", { 0xff, 0x00, 0xff } },
	{ "white",   { 0xff, 0xff, 0xff } },
};

#define BLINK_ON_MS   150
#define BLINK_OFF_MS  200
#define BLINK_GAP_MS  400
#define DEBOUNCE_MS   40

static const struct gpio_dt_spec usr_led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec btn2 =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), btn2_gpios);

static uint8_t colour_idx;
static struct k_work_delayable led_work;
static int led_step; /* 0..2*idx-1 blinking, then final state */

static void led_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	int blinks = colour_idx * 2;

	if (led_step < blinks) {
		bool on = (led_step % 2) == 0;

		gpio_pin_set_dt(&usr_led, on);
		led_step++;
		k_work_reschedule(&led_work, K_MSEC(on ? BLINK_ON_MS :
			(led_step == blinks ? BLINK_GAP_MS : BLINK_OFF_MS)));
		return;
	}
	gpio_pin_set_dt(&usr_led, colour_idx != 0);
}

static void led_show(void)
{
	gpio_pin_set_dt(&usr_led, 0);
	led_step = 0;
	k_work_reschedule(&led_work, K_MSEC(BLINK_GAP_MS));
}

/* -------------------------------------------------------------- BLE central */

static struct bt_conn *peer;
static uint16_t rgb_handle; /* 0 = not discovered yet */
static struct bt_gatt_discover_params disc_params;
static const struct bt_uuid_128 rgb_chr_uuid = BT_UUID_INIT_128(RGB_CHR_UUID_VAL);
static struct k_work_delayable scan_work;

static void rgb_send(void)
{
	if (!peer || !rgb_handle) {
		printk("# BLE: not linked, colour kept locally\n");
		last_send = CON_SEND_LOCAL;
		return;
	}
	int err = bt_gatt_write_without_response(peer, rgb_handle,
						 colours[colour_idx].rgb,
						 RGB_FRAME_LEN, false);
	printk("# BLE: send %s -> %s\n", colours[colour_idx].name,
	       err ? "failed" : "ok");
	last_send = err ? CON_SEND_FAIL : CON_SEND_OK;
	if (!err) {
		send_count++;
	}
}

static uint8_t discover_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			   struct bt_gatt_discover_params *params)
{
	if (!attr) {
		if (!rgb_handle) {
			printk("# BLE: RGB characteristic not found\n");
			bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
		return BT_GATT_ITER_STOP;
	}

	const struct bt_gatt_chrc *chrc = attr->user_data;

	rgb_handle = chrc->value_handle;
	link = CON_LINK_LINKED;
	printk("# BLE: RGB char handle 0x%04x, linked\n", rgb_handle);
	rgb_send(); /* push the current colour */
	return BT_GATT_ITER_STOP;
}

static bool ad_name_cb(struct bt_data *data, void *user)
{
	bool *match = user;

	if (data->type == BT_DATA_NAME_COMPLETE ||
	    data->type == BT_DATA_NAME_SHORTENED) {
		*match = data->data_len == strlen(RGB_PEER_NAME) &&
			 memcmp(data->data, RGB_PEER_NAME, data->data_len) == 0;
		return false;
	}
	return true;
}

static void device_found(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
			 struct net_buf_simple *ad)
{
	bool match = false;
	char s[BT_ADDR_LE_STR_LEN];

	if (peer || (type != BT_GAP_ADV_TYPE_ADV_IND &&
		     type != BT_GAP_ADV_TYPE_ADV_DIRECT_IND)) {
		return;
	}
	bt_data_parse(ad, ad_name_cb, &match);
	if (!match) {
		return;
	}

	bt_addr_le_to_str(addr, s, sizeof(s));
	printk("# BLE: found %s %s rssi %d, connecting\n", RGB_PEER_NAME, s, rssi);

	if (bt_le_scan_stop()) {
		return;
	}
	link = CON_LINK_CONNECTING;
	int err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN,
				    BT_LE_CONN_PARAM_DEFAULT, &peer);
	if (err) {
		link = CON_LINK_SCANNING;
		printk("# BLE: create conn failed (%d)\n", err);
		peer = NULL;
		k_work_reschedule(&scan_work, K_MSEC(500));
	}
}

static void scan_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	int err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, device_found);

	if (err && err != -EALREADY) {
		printk("# BLE: scan start failed (%d), retry\n", err);
		k_work_reschedule(&scan_work, K_SECONDS(1));
		return;
	}
	link = CON_LINK_SCANNING;
	printk("# BLE: scanning for %s\n", RGB_PEER_NAME);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (conn != peer) {
		return;
	}
	if (err) {
		printk("# BLE: connect failed (0x%02x)\n", err);
		link = CON_LINK_SCANNING;
		bt_conn_unref(peer);
		peer = NULL;
		k_work_reschedule(&scan_work, K_MSEC(500));
		return;
	}
	printk("# BLE: connected, discovering\n");
	link = CON_LINK_DISCOVERING;

	rgb_handle = 0;
	disc_params.uuid = &rgb_chr_uuid.uuid;
	disc_params.func = discover_cb;
	disc_params.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	disc_params.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	disc_params.type = BT_GATT_DISCOVER_CHARACTERISTIC;
	int e = bt_gatt_discover(conn, &disc_params);

	if (e) {
		printk("# BLE: discover failed (%d)\n", e);
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn != peer) {
		return;
	}
	printk("# BLE: disconnected (0x%02x)\n", reason);
	link = CON_LINK_SCANNING;
	bt_conn_unref(peer);
	peer = NULL;
	rgb_handle = 0;
	k_work_reschedule(&scan_work, K_MSEC(500));
}

BT_CONN_CB_DEFINE(conn_cbs) = {
	.connected = connected,
	.disconnected = disconnected,
};

/* ------------------------------------------------------------------ button */

static struct gpio_callback btn_cb;
static struct k_work_delayable btn_work;

static void btn_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	if (gpio_pin_get_dt(&btn2) != 1) {
		return; /* bounce */
	}
	colour_idx = (colour_idx + 1) % ARRAY_SIZE(colours);
	press_count++;
	printk("# BTN2: colour %u %s\n", colour_idx, colours[colour_idx].name);
	led_show();
	rgb_send();
}

static void btn_isr(const struct device *dev, struct gpio_callback *cb,
		    uint32_t pins)
{
	k_work_reschedule(&btn_work, K_MSEC(DEBOUNCE_MS));
}

/* --------------------------------------------------------------- I2C target */

static const struct device *const i2c_dev = DEVICE_DT_GET(DT_NODELABEL(i2c22));
static uint8_t tx_frame[CON_FRAME_LEN];
static volatile uint8_t req_colour;
static struct k_work cmd_work;

static void cmd_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	colour_idx = req_colour;
	printk("# I2C: console set colour %u %s\n", colour_idx,
	       colours[colour_idx].name);
	led_show();
	rgb_send();
}

static int tgt_read_requested(struct i2c_target_config *cfg, uint8_t **ptr,
			      uint32_t *len)
{
	ARG_UNUSED(cfg);
	tx_frame[0] = CON_MAGIC;
	tx_frame[1] = CON_VERSION;
	tx_frame[2] = link;
	tx_frame[3] = colour_idx;
	tx_frame[4] = press_count;
	tx_frame[5] = send_count;
	tx_frame[6] = last_send;
	tx_frame[7] = 0;
	for (int i = 0; i < CON_FRAME_LEN - 1; i++) {
		tx_frame[7] ^= tx_frame[i];
	}
	*ptr = tx_frame;
	*len = sizeof(tx_frame);
	return 0;
}

static void tgt_write_received(struct i2c_target_config *cfg, uint8_t *ptr,
			       uint32_t len)
{
	ARG_UNUSED(cfg);
	if (len == 2 && ptr[0] == CON_CMD_SET_COLOUR &&
	    ptr[1] < ARRAY_SIZE(colours)) {
		req_colour = ptr[1];
		k_work_submit(&cmd_work);
	}
}

static const struct i2c_target_callbacks tgt_cbs = {
	.buf_write_received = tgt_write_received,
	.buf_read_requested = tgt_read_requested,
};

static struct i2c_target_config tgt_cfg = {
	.address = CONFIG_APP_CONSOLE_ADDR,
	.callbacks = &tgt_cbs,
};

/* -------------------------------------------------------------------- main */

int main(void)
{
	printk("# NODIC_3v3 L15 console link (I2C target 0x%02x)\n",
	       CONFIG_APP_CONSOLE_ADDR);

	gpio_pin_configure_dt(&usr_led, GPIO_OUTPUT_INACTIVE);
	k_work_init_delayable(&led_work, led_work_fn);
	k_work_init(&cmd_work, cmd_work_fn);

	if (!device_is_ready(i2c_dev)) {
		printk("# I2C: twis22 not ready\n");
	} else {
		int e = i2c_target_register(i2c_dev, &tgt_cfg);

		printk("# I2C: target register %s (%d)\n", e ? "failed" : "ok", e);
	}

	k_work_init_delayable(&btn_work, btn_work_fn);
	if (gpio_is_ready_dt(&btn2)) {
		gpio_pin_configure_dt(&btn2, GPIO_INPUT);
		gpio_init_callback(&btn_cb, btn_isr, BIT(btn2.pin));
		gpio_add_callback_dt(&btn2, &btn_cb);
		gpio_pin_interrupt_configure_dt(&btn2, GPIO_INT_EDGE_TO_ACTIVE);
	} else {
		printk("# BTN2 gpio not ready\n");
	}

	k_work_init_delayable(&scan_work, scan_work_fn);
	int err = bt_enable(NULL);

	if (err) {
		printk("# BLE: bt_enable failed (%d)\n", err);
	} else {
		k_work_reschedule(&scan_work, K_NO_WAIT);
	}
	return 0;
}
