/*
 * NODIC_3v3 RGB link protocol, shared by l15_power_hub (central) and
 * c52840_rgb (peripheral).
 *
 * Service  : RGB_SVC_UUID
 * Char     : RGB_CHR_UUID, Write / Write Without Response, 3 bytes [r][g][b]
 *            each byte 0..255; 0 = channel off.
 * Adv name : RGB_PEER_NAME (the central connects by this name).
 */
#ifndef RGB_PROTO_H
#define RGB_PROTO_H

#include <zephyr/bluetooth/uuid.h>

#define RGB_PEER_NAME "NODIC_RGB"

/* 6e400100-b5a3-f393-e0a9-e50e24dc4a3c */
#define RGB_SVC_UUID_VAL \
	BT_UUID_128_ENCODE(0x6e400100, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dc4a3c)
/* 6e400101-b5a3-f393-e0a9-e50e24dc4a3c */
#define RGB_CHR_UUID_VAL \
	BT_UUID_128_ENCODE(0x6e400101, 0xb5a3, 0xf393, 0xe0a9, 0xe50e24dc4a3c)

#define RGB_SVC_UUID BT_UUID_DECLARE_128(RGB_SVC_UUID_VAL)
#define RGB_CHR_UUID BT_UUID_DECLARE_128(RGB_CHR_UUID_VAL)

#define RGB_FRAME_LEN 3

#endif
