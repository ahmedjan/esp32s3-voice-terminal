# -*- coding: utf-8 -*-
"""生成 12x12 中文点阵字库头文件 src/cn_font.h
覆盖：GB2312 一级汉字(3755) + 常用标点 + main.cpp 里已出现的所有汉字
用法：python gen_cn_font.py
说明：12px 宋体清晰度最佳（11px 笔画会拆散）；底部贴边通过 UI 布局留白解决。
"""
import os, re
from PIL import Image, ImageDraw, ImageFont

FONT_PATH = "C:/Windows/Fonts/simsun.ttc"
SIZE = 12
OUT = os.path.join(os.path.dirname(__file__), "src", "cn_font.h")

chars = set()
# 1) GB2312 一级汉字
for row in range(16, 56):
    for col in range(1, 95):
        try:
            b = bytes([0xB0 + (row - 16), 0xA1 + (col - 1)])
            chars.add(b.decode("gb2312"))
        except Exception:
            pass
# 2) 常用中文标点/全角符号
for ch in "，。！？：；、·…—（）《》【】“”‘’～　":
    chars.add(ch)
# 3) main.cpp 中出现的所有非 ASCII 字符，保证界面文字一定有字模
try:
    src = open(os.path.join(os.path.dirname(__file__), "src", "main.cpp"), encoding="utf-8").read()
    for ch in src:
        if ord(ch) > 0x7F:
            chars.add(ch)
except Exception as e:
    print("warn scan main.cpp:", e)

font = ImageFont.truetype(FONT_PATH, SIZE)
unis = sorted(ord(c) for c in chars)
print("glyphs:", len(unis))

glyphs = bytearray()
for uni in unis:
    img = Image.new("L", (SIZE, SIZE), 0)
    d = ImageDraw.Draw(img)
    # 12px 宋体字形实际占行 1..12（共12行），画布只有12行，直接画在 y=0 会裁掉底部最后一行。
    # 统一上移 1px（y=-1），让完整字形落在行 0..11，底部不再缺像素。
    d.text((0, -1), chr(uni), font=font, fill=255)
    px = img.load()
    for y in range(SIZE):
        bits = 0
        for x in range(SIZE):
            if px[x, y] > 80:
                bits |= 1 << (15 - x)
        glyphs.append((bits >> 8) & 0xFF)
        glyphs.append(bits & 0xFF)

with open(OUT, "w", encoding="utf-8") as f:
    f.write("// 自动生成，勿手改。python gen_cn_font.py\n")
    f.write("#pragma once\n#include <stdint.h>\n\n")
    f.write("#define CN_FONT_W 12\n#define CN_FONT_H 12\n")
    f.write("#define CN_FONT_BYTES (CN_FONT_H * 2)\n")
    f.write(f"#define CN_FONT_COUNT {len(unis)}\n\n")
    f.write("static const uint16_t CN_FONT_UNI[CN_FONT_COUNT] = {\n")
    for i in range(0, len(unis), 16):
        f.write("  " + ",".join("0x%04X" % u for u in unis[i:i + 16]) + ",\n")
    f.write("};\n\n")
    f.write("// 每个字 12 行 x 12 列，每行 2 字节(高字节在前，bit15=最左像素)\n")
    f.write("static const uint8_t CN_FONT_BMP[CN_FONT_COUNT * CN_FONT_BYTES] = {\n")
    for i in range(0, len(glyphs), 16):
        f.write("  " + ",".join("0x%02X" % b for b in glyphs[i:i + 16]) + ",\n")
    f.write("};\n")
print("wrote", OUT, os.path.getsize(OUT), "bytes")
