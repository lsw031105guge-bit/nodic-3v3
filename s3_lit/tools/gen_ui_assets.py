#!/usr/bin/env python3
"""Generate compact RGB565/alpha images and 4-bit UI fonts for s3_lit.

The XIAO SVG files are wrappers around transparent PNGs.  This script keeps the
original artwork but reduces it to the size used by the 480 px display.  Font
glyphs are limited to characters that actually occur in main.c.
"""

from __future__ import annotations

import base64
import math
import re
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont, ImageSequence


ROOT = Path(__file__).resolve().parents[1]
WORKSPACE = ROOT.parents[1]
MAIN_C = ROOT / "main" / "main.c"
OUT_C = ROOT / "main" / "ui_assets.c"
OUT_H = ROOT / "main" / "ui_assets.h"
FONT_PATH = Path("/System/Library/Fonts/Supplemental/Arial Unicode.ttf")


def make_idle_animation() -> tuple[int, int]:
    """Each frame is a 256-entry RGB565 palette followed by pixel indices."""
    size = 356
    data = bytearray()
    with Image.open(WORKSPACE / "霓虹舞台点击体验动画.gif") as gif:
        for frame in ImageSequence.Iterator(gif):
            rgba = frame.convert("RGBA").resize((size, size), Image.Resampling.LANCZOS)
            rgb = Image.new("RGB", rgba.size, "#0c1019")
            rgb.paste(rgba, mask=rgba.getchannel("A"))
            indexed = rgb.quantize(colors=256)
            palette = indexed.getpalette()
            palette += [0] * (768 - len(palette))
            for r, g, b in zip(palette[::3], palette[1::3], palette[2::3]):
                value = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
                data.extend(value.to_bytes(2, "big"))
            data.extend(indexed.tobytes())
        count = gif.n_frames
    (ROOT / "main" / "idle_animation.bin").write_bytes(data)
    return size, count


def c_bytes(data: bytes, columns: int = 16) -> str:
    rows = []
    for i in range(0, len(data), columns):
        rows.append("    " + ", ".join(f"0x{x:02x}" for x in data[i : i + columns]) + ",")
    return "\n".join(rows)


def load_svg_png(path: Path) -> Image.Image:
    text = path.read_text(encoding="utf-8")
    match = re.search(r"base64,([^\"]+)", text)
    if not match:
        raise RuntimeError(f"No embedded PNG found in {path}")
    from io import BytesIO

    return Image.open(BytesIO(base64.b64decode(match.group(1)))).convert("RGBA")


def make_image(name: str, path: Path, max_w: int = 104, max_h: int = 132) -> tuple[str, int, int]:
    image = load_svg_png(path)
    alpha_box = image.getchannel("A").getbbox()
    if alpha_box:
        image = image.crop(alpha_box)
    scale = min(max_w / image.width, max_h / image.height)
    size = (max(1, round(image.width * scale)), max(1, round(image.height * scale)))
    image = image.resize(size, Image.Resampling.LANCZOS)

    packed = bytearray()
    for r, g, b, a in image.getdata():
        rgb565 = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
        packed.extend((rgb565 >> 8, rgb565 & 0xFF, a))
    block = (
        f"static const uint8_t {name}_data[] = {{\n{c_bytes(bytes(packed))}\n}};\n"
        f"const ui_image_t {name} = {{ {size[0]}, {size[1]}, {name}_data }};\n"
    )
    return block, size[0], size[1]


def make_font(size: int, chars: list[str]) -> str:
    font = ImageFont.truetype(str(FONT_PATH), size=size)
    ascent, descent = font.getmetrics()
    line_height = ascent + descent + 2
    glyph_rows: list[str] = []
    bitmap = bytearray()

    for ch in chars:
        advance = max(1, math.ceil(font.getlength(ch)))
        # 所有字符共用同一条 baseline。旧版使用 anchor="lt"，会把每个字形
        # 自身的最高点对齐，导致“返回”、中英文和标点明显上下跳动。
        bbox = font.getbbox(ch, anchor="ls")
        width = max(advance + 2, bbox[2] + 2)
        canvas = Image.new("L", (width, line_height), 0)
        draw = ImageDraw.Draw(canvas)
        draw.text((1, ascent), ch, font=font, fill=255, anchor="ls")

        offset = len(bitmap)
        px = list(canvas.getdata())
        for i in range(0, len(px), 2):
            hi = (px[i] + 8) // 17
            lo = (px[i + 1] + 8) // 17 if i + 1 < len(px) else 0
            bitmap.append((min(15, hi) << 4) | min(15, lo))
        glyph_rows.append(
            f"    {{ 0x{ord(ch):04x}, {offset}, {width}, {line_height}, {advance} }},"
        )

    return (
        f"static const uint8_t font_{size}_bitmap[] = {{\n{c_bytes(bytes(bitmap))}\n}};\n"
        f"static const ui_glyph_t font_{size}_glyphs[] = {{\n"
        + "\n".join(glyph_rows)
        + "\n};\n"
        f"const ui_font_t ui_font_{size} = {{ font_{size}_glyphs, "
        f"sizeof(font_{size}_glyphs) / sizeof(font_{size}_glyphs[0]), "
        f"font_{size}_bitmap, {line_height} }};\n"
    )


def main() -> None:
    if not FONT_PATH.exists():
        raise SystemExit(f"Font not found: {FONT_PATH}")

    source = MAIN_C.read_text(encoding="utf-8")
    string_literals = "".join(re.findall(r'"(?:\\.|[^"\\])*"', source))
    wanted = {chr(c) for c in range(0x20, 0x7F)}
    wanted.update(ch for ch in string_literals if ord(ch) >= 0x80 and ch not in "\r\n\t")
    wanted.update("µ·→≈")
    chars = sorted(wanted, key=ord)

    image_specs = [
        ("ui_img_nrf54l15", WORKSPACE / "RES" / "xiao" / "XIAO nRF54L15 Front.svg"),
        ("ui_img_nrf52840", WORKSPACE / "RES" / "xiao" / "XIAO nRF52840 Fornt.svg"),
    ]
    image_blocks = [make_image(name + "_large", path, 124, 160)[0]
                    for name, path in image_specs]
    font_blocks = [make_font(size, chars) for size in (16, 20, 28, 36)]

    idle_size, idle_frames = make_idle_animation()
    OUT_H.write_text(
        """#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t codepoint;
    uint32_t bitmap_offset;
    uint8_t width;
    uint8_t height;
    uint8_t advance;
} ui_glyph_t;

typedef struct {
    const ui_glyph_t *glyphs;
    size_t glyph_count;
    const uint8_t *bitmap;
    uint8_t line_height;
} ui_font_t;

typedef struct {
    uint16_t width;
    uint16_t height;
    const uint8_t *data; /* big-endian RGB565 + alpha */
} ui_image_t;

extern const ui_font_t ui_font_16;
extern const ui_font_t ui_font_20;
extern const ui_font_t ui_font_28;
extern const ui_font_t ui_font_36;
extern const ui_image_t ui_img_nrf54l15_large;
extern const ui_image_t ui_img_nrf52840_large;
""" + f"\n#define UI_IDLE_SIZE {idle_size}\n#define UI_IDLE_FRAMES {idle_frames}\n",
        encoding="utf-8",
    )
    OUT_C.write_text(
        '#include "ui_assets.h"\n\n' + "\n".join(image_blocks + font_blocks),
        encoding="utf-8",
    )
    print(f"generated {OUT_C.relative_to(ROOT)} ({OUT_C.stat().st_size:,} bytes)")
    print(f"glyphs: {len(chars)} at 16/20/28/36 px")


if __name__ == "__main__":
    main()
