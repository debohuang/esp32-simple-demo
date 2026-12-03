# -*- coding: utf-8 -*-
# 生成中文星期点阵 -> weekdays.h（Adafruit GFX drawBitmap 格式：LSB 在前，行按字节对齐）
from PIL import Image, ImageDraw, ImageFont

FONT = "C:/Windows/Fonts/simhei.ttf"   # 黑体
SIZE = 15
H = 16
OUT = r"E:\embedded\project\esp32-simple-demo\esp32_oled_clock\weekdays.h"

font = ImageFont.truetype(FONT, SIZE)
names = ["星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"]
keys = ["SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"]

metrics = []
maxw = 0
for s in names:
    bbox = font.getbbox(s)           # (l, t, r, b)
    w = bbox[2] - bbox[0]
    maxw = max(maxw, w)
    metrics.append((s, bbox, w))

W = maxw + 2
print("bitmap size WxH = %dx%d" % (W, H))


def pack(img, w, h):
    data = []
    rowbytes = (w + 7) // 8
    for y in range(h):
        for bx in range(rowbytes):
            byte = 0
            for bit in range(8):
                x = bx * 8 + bit
                if x < w and img.getpixel((x, y)):
                    byte |= (1 << (7 - bit))  # MSB 在前：最左像素=最高位
            data.append(byte)
    return data


arrays = []
for s, bbox, w in metrics:
    img = Image.new("1", (W, H), 0)
    d = ImageDraw.Draw(img)
    xoff = (W - w) // 2 - bbox[0]
    yoff = -bbox[1]
    d.text((xoff, yoff), s, font=font, fill=1)
    arrays.append((s, pack(img, W, H)))

with open(OUT, "w", encoding="utf-8") as f:
    f.write("// 自动生成：中文星期点阵 (SimHei %dpx, %dx%d)\n" % (SIZE, W, H))
    f.write("#pragma once\n")
    f.write("#define WD_W %d\n#define WD_H %d\n\n" % (W, H))
    for (s, data), k in zip(arrays, keys):
        f.write("// %s\n" % s)
        f.write("const unsigned char wd_%s[%d] = {" % (k, len(data)))
        f.write(",".join(str(b) for b in data))
        f.write("};\n\n")
    f.write("const unsigned char* const wd_bmp[7] = {")
    f.write(",".join("wd_%s" % k for k in keys))
    f.write("};\n")

print("已生成:", OUT)
