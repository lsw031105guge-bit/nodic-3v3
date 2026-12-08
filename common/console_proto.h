/*
 * NODIC_3v3 console link, shared by l15_console_link (I2C target, nRF54L15)
 * and s3_console (I2C master, XIAO ESP32-S3 on the AMOLED console).
 * Plain C, no SDK headers.
 *
 * Bus: NODIC D4/D5 = console I2C1 (J3 pins 6/7). The S3 is the only master.
 *
 * Read  : the master reads CON_FRAME_LEN bytes (no register pointer):
 *   [0] CON_MAGIC
 *   [1] CON_VERSION
 *   [2] link state, enum con_link
 *   [3] colour index 0..7 (same table as l15_power_hub)
 *   [4] BTN2 press counter (wraps at 256)
 *   [5] send counter: +1 every successful write to the 52840 (wraps)
 *   [6] last send result, enum con_send
 *   [7] XOR of bytes 0..6
 *
 * Write : [CON_CMD_SET_COLOUR][idx]  select colour idx and send it, the same
 *         as pressing BTN2 (lets the touch screen change the colour).
 */
#ifndef CONSOLE_PROTO_H
#define CONSOLE_PROTO_H

#define CON_I2C_ADDR       0x42
#define CON_FRAME_LEN      8
#define CON_MAGIC          0xC5
#define CON_VERSION        1
#define CON_CMD_SET_COLOUR 0x01
#define CON_COLOUR_COUNT   8

enum con_link {
	CON_LINK_OFF = 0,     /* bt_enable failed */
	CON_LINK_SCANNING,
	CON_LINK_CONNECTING,
	CON_LINK_DISCOVERING,
	CON_LINK_LINKED,
};

enum con_send {
	CON_SEND_NONE = 0,
	CON_SEND_OK,
	CON_SEND_FAIL,
	CON_SEND_LOCAL,       /* not linked, colour kept for later */
};

#endif
