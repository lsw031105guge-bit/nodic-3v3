#!/usr/bin/env bash
# One-click build + sign + flash for XIAO nRF54LM20B (NODIC_3v3 power DUT)
# Usage: ./flash.sh   (or PORT=/dev/cu.usbmodem1101 ./flash.sh)
#
# Enter DFU: hold B0 (P0.09) -> RST -> release B0. (1200-baud soft touch does
# NOT work on these Zephyr+mcuboot demos.)
# Version must be higher than the image in slot0. Override with IMGVER=...
set -e

PROJ="$(cd "$(dirname "$0")" && pwd)"
BUILD="$PROJ/.pio/build/seeed-xiao-nrf54lm20b"
PY="$HOME/.platformio/penv/.zephyr-4.4.0/bin/python"
IMG="$HOME/.platformio/packages/framework-zephyr-nrf54lm20/_pio/bootloader/mcuboot/scripts/imgtool.py"
KEY="$HOME/.platformio/packages/framework-zephyr-nrf54lm20/_pio/bootloader/mcuboot/root-ed25519.pem"
NRFUTIL="$HOME/.platformio/nrfutil/nrfutil-8.2.0-aarch64-apple-darwin/nrfutil-aarch64-apple-darwin-8.2.0/data/bin/nrfutil"

if [ -z "$PORT" ]; then
  # 优先按 VID 0x2886 (Seeed) 匹配 M20B，避免误抓 s3 ESP32 等其它 CDC 端口。
  PORT="$("$HOME/.platformio/penv/.zephyr-4.4.0/bin/python" - <<'PYEOF' 2>/dev/null
import serial.tools.list_ports as L
for p in L.comports():
    if p.vid == 0x2886:
        print(p.device); break
PYEOF
)"
  if [ -z "$PORT" ]; then
    echo "ERROR: no Seeed (VID 0x2886) CDC port found — is the board in DFU mode?" >&2
    exit 1
  fi
  echo "==> auto-detected serial port (VID 0x2886): $PORT"
fi

# (BLE: observer 0.0.140, advertising 0.0.141, central_gatt 0.0.142,
#  cs initiator 0.0.143 / reflector 0.0.144,
#  low_power: system_on_sleep 0.0.150 / system_off 0.0.151)
IMGVER="${IMGVER:-0.0.173}"

echo "==> 1/3 build"
pio run

echo "==> 2/3 imgtool sign (ed25519 + pure + pad, version $IMGVER)"
# 用 --pad 补齐到 slot 大小给 trailer，不再用 --confirm：
# nrfutil image-upload 上传时会重写 trailer、丢掉 imgtool 标的 permanent，
# 所以 --confirm 文件级标志无效。改由 app 开机 boot_write_img_confirmed() 自确认
# （prj.conf 开 CONFIG_FLASH=y → SOC_FLASH_NRF_RRAM → IMG_MANAGER 链路通）。
"$PY" "$IMG" sign \
  --key "$KEY" --pure --pad \
  --header-size 0x800 --align 16 \
  --version "$IMGVER" --slot-size 0x1BE000 \
  "$BUILD/firmware.bin" "$BUILD/firmware.signed.bin"

echo "==> 3/3 nrfutil mcu-manager upload (make sure the board is in DFU)"
if NRFUTIL_HOME="$HOME/.platformio/nrfutil" "$NRFUTIL" mcu-manager serial image-upload \
  --firmware "$BUILD/firmware.signed.bin" \
  --serial-port "$PORT" --timeout 60 --json 2>&1 | tee /tmp/nrfutil_upload.json | \
  grep -q '"task_end".*"success"'; then
  echo "==> upload verified: task_end = success"
else
  echo "ERROR: upload did not report task_end success -- see /tmp/nrfutil_upload.json" >&2
  echo "       (likely the board is in app mode, not DFU. B0+RST to enter DFU.)" >&2
  exit 1
fi

echo "==> Done. NOW RESET THE BOARD BY PRESSING THE RST BUTTON ONCE."
echo "    DO NOT run 'nrfutil mcu-manager serial reset' (soft reset kills USB CDC)."
echo "    app 开机自确认 (boot_write_img_confirmed)，第二次 boot 不会 revert。"
echo "    BTN1(D0): IDLE<->ADV 切换。IDLE=红灯, ADV=蓝灯 'M20B_PWR' 100ms。"
