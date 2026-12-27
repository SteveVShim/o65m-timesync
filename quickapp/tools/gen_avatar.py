"""把方形头像源图裁成 192x192 圆形 RGBA 头像（四角透明）。

默认按人脸居中的比例裁切（针对 1439x1439 的源图调过），也可用参数微调。
源图不随仓库分发，仅在本机运行本脚本生成 src/common/images/avatar.png。

用法：
    python tools/gen_avatar.py E:/wyns.jpg
    python tools/gen_avatar.py E:/wyns.jpg --cx 0.50 --cy 0.472 --size 0.528

依赖：Pillow (pip install Pillow)
"""
import argparse
import os
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, '..', 'src', 'common', 'images', 'avatar.png')
PREVIEW = os.path.join(HERE, '..', '..', 'dist', 'avatar_preview.png')
S, K = 192, 4
W = S * K


def build(src_path, cx, cy, size):
    src = Image.open(src_path).convert('RGBA')
    w, h = src.size
    side = min(w, h) * size
    x, y = w * cx, h * cy
    box = (int(x - side / 2), int(y - side / 2), int(x + side / 2), int(y + side / 2))
    im = src.crop(box).resize((S, S), Image.LANCZOS)

    mb = Image.new('L', (W, W), 0)
    ImageDraw.Draw(mb).ellipse((0, 0, W - 1, W - 1), fill=255)
    im.putalpha(mb.resize((S, S), Image.LANCZOS))

    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    im.save(OUT)
    print('avatar:', os.path.normpath(OUT), im.size, im.mode,
          os.path.getsize(OUT), 'bytes')
    print('四角 alpha:', [im.getpixel(p)[3]
                         for p in [(0, 0), (191, 0), (0, 191), (191, 191)]])

    os.makedirs(os.path.dirname(PREVIEW), exist_ok=True)
    bg = Image.new('RGBA', (280, 280), (16, 16, 20, 255))
    bg.alpha_composite(im, (44, 44))
    bg.convert('RGB').save(PREVIEW)
    print('preview:', os.path.normpath(PREVIEW))


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('source', help='头像源图路径')
    p.add_argument('--cx', type=float, default=0.50, help='裁切中心 x 比例')
    p.add_argument('--cy', type=float, default=0.472, help='裁切中心 y 比例')
    p.add_argument('--size', type=float, default=0.528, help='裁切边长 / 短边比例')
    a = p.parse_args()
    build(a.source, a.cx, a.cy, a.size)
