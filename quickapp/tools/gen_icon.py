"""生成 192x192 圆形 RGBA 应用图标（纯代码绘制，无外部素材）。

设计：深色圆底 + 蓝色双环 + 12 刻度 + 10:10 指针 + 黄色秒针/中心点，
呼应「系统校时」界面里的 #ffd60a 状态色。4x 超采样圆形遮罩保证边缘
抗锯齿、四角完全透明（圆屏手表上不会被裁成方块）。

用法：python tools/gen_icon.py
依赖：Pillow (pip install Pillow)
"""
import math
import os
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, '..', 'src', 'common', 'images', 'icon.png')
PREVIEW = os.path.join(HERE, '..', '..', 'dist', 'icon_preview.png')

S, K = 192, 4
W = S * K
C = W / 2
R = W / 2 - 2 * K


def polar(deg, length):
    """12 点方向为 0 度，顺时针为正。"""
    a = math.radians(deg)
    return C + length * math.sin(a), C - length * math.cos(a)


def line_round(draw, p0, p1, width, fill):
    draw.line([p0, p1], fill=fill, width=width)
    r = width / 2
    for x, y in (p0, p1):
        draw.ellipse((x - r, y - r, x + r, y + r), fill=fill)


def build():
    im = Image.new('RGBA', (W, W), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)

    # 圆形底：由内到外的深色渐变（同心圆分层）
    steps = 72
    for i in range(steps, 0, -1):
        t = i / steps
        col = (
            int(9 + 13 * t),
            int(14 + 21 * t),
            int(24 + 35 * t),
            255,
        )
        rr = R * t
        d.ellipse((C - rr, C - rr, C + rr, C + rr), fill=col)

    # 外圈亮蓝环 + 内侧细环
    d.ellipse((C - R * 0.955, C - R * 0.955, C + R * 0.955, C + R * 0.955),
              outline=(46, 123, 255, 255), width=5 * K)
    d.ellipse((C - R * 0.875, C - R * 0.875, C + R * 0.875, C + R * 0.875),
              outline=(34, 72, 140, 255), width=2 * K)

    # 12 个刻度点，3/6/9/12 为主刻度
    for k in range(12):
        deg = k * 30
        major = k % 3 == 0
        rr = R * 0.735
        rad = (5 if major else 3) * K
        col = (232, 240, 255, 255) if major else (91, 125, 184, 255)
        x, y = polar(deg, rr)
        d.ellipse((x - rad, y - rad, x + rad, y + rad), fill=col)

    # 10:10 经典姿态
    # 分针：指向 2 点
    line_round(d, (C, C), polar(60, R * 0.63), 9 * K, (255, 255, 255, 255))
    # 时针：指向 10 点
    line_round(d, (C, C), polar(-60, R * 0.45), 13 * K, (187, 214, 255, 255))
    # 秒针：指向 6 点，尾部反向一小段
    x0, y0 = polar(0, -R * 0.16)
    x1, y1 = polar(180, R * 0.70)
    d.line([(x0, y0), (x1, y1)], fill=(255, 214, 10, 255), width=3 * K)
    # 中心点
    cr = 8 * K
    d.ellipse((C - cr, C - cr, C + cr, C + cr), fill=(255, 214, 10, 255))
    cr2 = 3 * K
    d.ellipse((C - cr2, C - cr2, C + cr2, C + cr2), fill=(12, 18, 30, 255))

    # 4x 超采样圆形 alpha 遮罩
    mb = Image.new('L', (W, W), 0)
    ImageDraw.Draw(mb).ellipse((0, 0, W - 1, W - 1), fill=255)
    # 先缩到目标尺寸再套遮罩，保证边缘抗锯齿
    out = im.resize((S, S), Image.LANCZOS)
    out.putalpha(mb.resize((S, S), Image.LANCZOS))

    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    out.save(OUT)
    print('icon:', os.path.normpath(OUT), out.size, out.mode,
          os.path.getsize(OUT), 'bytes')
    print('四角 alpha:', [out.getpixel(p)[3]
                         for p in [(0, 0), (191, 0), (0, 191), (191, 191)]])

    os.makedirs(os.path.dirname(PREVIEW), exist_ok=True)
    bg = Image.new('RGBA', (280, 280), (16, 16, 20, 255))
    bg.alpha_composite(out, (44, 44))
    bg.convert('RGB').save(PREVIEW)
    print('preview:', os.path.normpath(PREVIEW))


if __name__ == '__main__':
    build()
