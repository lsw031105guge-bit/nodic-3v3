/*
 * NODIC_3v3 U2 — XIAO nRF52840 RGB peripheral
 * ----------------------------------------------------------------------------
 * Advertises RGB_PEER_NAME (connectable, name in the advertising data) and
 * exposes the RGB service from common/rgb_proto.h. The central (U3 54L15)
 * writes 3 bytes [r][g][b]. Each channel is on when its byte is non-zero
 * (the onboard RGB LED is plain GPIO, active-low).
 * Advertising restarts after every disconnect. Logs go to USB CDC.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#include "rgb_proto.h"

static const struct gpio_dt_spec leds[RGB_FRAME_LEN] = {
	GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios), /* R */
	GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios), /* G */
	GPIO_DT_SPEC_GET(DT_ALIAS(led2), gpios), /* B */
};

static uint8_t rgb[RGB_FRAME_LEN];
static struct k_work adv_work;

static void rgb_apply(void)
{
	for (int i = 0; i < RGB_FRAME_LEN; i++) {
		gpio_pin_set_dt(&leds[i], rgb[i] != 0);
	}
	printk("[RGB] r=%u g=%u b=%u\n", rgb[0], rgb[1], rgb[2]);
}

static ssize_t rgb_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 const void *buf, uint16_t len, uint16_t offset,
			 uint8_t flags)
{
	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (len != RGB_FRAME_LEN) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	memcpy(rgb, buf, RGB_FRAME_LEN);
	rgb_apply();
	return len;
}

static ssize_t rgb_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			void *buf, uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, rgb, sizeof(rgb));
}

BT_GATT_SERVICE_DEFINE(rgb_svc,
	BT_GATT_PRIMARY_SERVICE(RGB_SVC_UUID),
	BT_GATT_CHARACTERISTIC(RGB_CHR_UUID,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE |
			       BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
			       rgb_read, rgb_write, NULL),
);

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_NAME_COMPLETE, RGB_PEER_NAME, sizeof(RGB_PEER_NAME) - 1),
};

static const struct bt_data sd[] = {
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, RGB_SVC_UUID_VAL),
};

static void adv_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad),
				  sd, ARRAY_SIZE(sd));

	if (err && err != -EALREADY) {
		printk("[RGB] adv start failed (%d)\n", err);
		return;
	}
	printk("[RGB] advertising as %s\n", RGB_PEER_NAME);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	char s[BT_ADDR_LE_STR_LEN];

	bt_addr_le_to_str(bt_conn_get_dst(conn), s, sizeof(s));
	if (err) {
		printk("[RGB] connect from %s failed (0x%02x)\n", s, err);
		return;
	}
	printk("[RGB] connected %s\n", s);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	printk("[RGB] disconnected (0x%02x)\n", reason);
}

static void recycled(void)
{
	/* connection object freed -> safe to advertise again */
	k_work_submit(&adv_work);
}

BT_CONN_CB_DEFINE(conn_cbs) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
};

int main(void)
{
	for (int i = 0; i < RGB_FRAME_LEN; i++) {
		gpio_pin_configure_dt(&leds[i], GPIO_OUTPUT_INACTIVE);
	}

	k_work_init(&adv_work, adv_work_fn);
	int err = bt_enable(NULL);

	if (err) {
		printk("[RGB] bt_enable failed (%d)\n", err);
		return 0;
	}
	printk("[RGB] NODIC_3v3 52840 RGB peripheral\n");
	k_work_submit(&adv_work);
	return 0;
}
