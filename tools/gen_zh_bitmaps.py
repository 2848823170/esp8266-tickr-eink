"""Generate compact 1-bit Chinese glyph bitmaps from SimSun 12px pixel strikes."""
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

FONT_PATH = r"C:\Windows\Fonts\simsun.ttc"
OUT_HEADER = str(Path(__file__).resolve().parent.parent / "include" / "zh_bitmaps.h")

LABELS = [
    ("ZH_HIGH",       "高"),
    ("ZH_LOW",        "低"),
    ("ZH_KLINE",      "K线"),
    ("ZH_TREND",      "走势"),
    ("ZH_LOW_BAT",    "电量过低，进入保护休眠"),
    ("ZH_NET_DOWN",   "网络已断开"),
    ("ZH_FETCH_FAIL", "行情获取失败"),
    ("ZH_LOADING",    "加载中..."),
    ("ZH_SYNCING",    "同步中..."),
]

def render_1bit_label(text: str, font_size: int = 12):
    font = ImageFont.truetype(FONT_PATH, font_size)
    dummy = Image.new("1", (320, 32), 0)
    d = ImageDraw.Draw(dummy)
    bbox = d.textbbox((0, 0), text, font=font)
    w = max(1, bbox[2] - bbox[0])
    h = max(12, bbox[3] - bbox[1])
    img = Image.new("1", (w, h), 0)
    d2 = ImageDraw.Draw(img)
    d2.text((-bbox[0], -bbox[1]), text, fill=1, font=font)
    bw, bh = img.size
    stride = (bw + 7) // 8
    raw = []
    for y in range(bh):
        for bx in range(stride):
            byte_val = 0
            for bit in range(8):
                px = bx * 8 + bit
                if px < bw and img.getpixel((px, y)):
                    byte_val |= (0x80 >> bit)
            raw.append(byte_val)
    return bw, bh, raw

lines = [
    "#pragma once",
    "#include <Arduino.h>",
    "#include <pgmspace.h>",
    "",
    "struct ZhBitmap {",
    "  uint16_t w;",
    "  uint16_t h;",
    "const uint8_t* data;",
    "};",
    "",
]

for name, text in LABELS:
    w, h, raw = render_1bit_label(text, 12)
    hex_items = ", ".join(f"0x{b:02X}" for b in raw)
    lines.append(f"// \"{text}\" ({w}x{h})")
    lines.append(f"const uint8_t {name}_DATA[] PROGMEM = {{ {hex_items} }};")
    lines.append(f"const ZhBitmap {name} = {{ {w}, {h}, {name}_DATA }};")
    lines.append("")

with open(OUT_HEADER, "w", encoding="utf-8") as f:
    f.write("\n".join(lines) + "\n")

print(f"Generated {OUT_HEADER}.")
