"""Turn a controller photo on a white background into the pause-screen
picture (tt_gccon_body) and its glow mask (tt_gccon_light), in the game's
style: white outer rim + black outline, at 512x512 (2x the original).

usage: xbox_photo.py <photo> <out dir>
"""
import sys
from PIL import Image, ImageDraw, ImageFilter, ImageChops

src, out = sys.argv[1], sys.argv[2]
im = Image.open(src).convert('RGB')
W, H = im.size
# Background = near-white region connected to the border (flood fill).
key = im.copy()
for seed in ((0, 0), (W-1, 0), (0, H-1), (W-1, H-1)):
    ImageDraw.floodfill(key, seed, (255, 0, 255), thresh=60)
bg = Image.eval(ImageChops.difference(key, Image.new('RGB', (W, H), (255, 0, 255))).convert('L'),
                lambda v: 255 if v < 8 else 0)
mask = ImageChops.invert(bg).filter(ImageFilter.MinFilter(3)).filter(ImageFilter.GaussianBlur(1))
bbox = mask.point(lambda v: 255 if v > 128 else 0).getbbox()
im, mask = im.crop(bbox), mask.crop(bbox)

S = 1024                                   # work size, shipped at 512
FOOT_W, CX, CY = 0.74, 0.495, 0.535        # footprint of the GameCube picture
scale = S * FOOT_W / im.width
size = (round(im.width * scale), round(im.height * scale))
im, mask = im.resize(size, Image.LANCZOS), mask.resize(size, Image.LANCZOS)
ox, oy = round(S * CX - size[0] / 2), round(S * CY - size[1] / 2)
m = Image.new('L', (S, S), 0); m.paste(mask, (ox, oy))

def grow(mk, px):
    return mk.filter(ImageFilter.GaussianBlur(px / 2)).point(lambda v: 255 if v > 6 else 0) \
             .filter(ImageFilter.GaussianBlur(1.2))
black = grow(m, 7)
white = grow(black, 10)
canvas = Image.new('RGBA', (S, S), (0, 0, 0, 0))
canvas.paste((255, 255, 255, 255), (0, 0), white)
canvas.paste((16, 16, 18, 255), (0, 0), black)
photo = Image.new('RGBA', (S, S), (0, 0, 0, 0)); photo.paste(im.convert('RGBA'), (ox, oy))
# A touch brighter: the pause screen draws it over a dark backdrop.
photo = Image.eval(photo, lambda v: min(255, int(v * 1.12 + 6)))
canvas.paste(photo, (0, 0), m)
canvas.resize((512, 512), Image.LANCZOS).save(f'{out}/gccon_body.png')
glow = white.resize((512, 512), Image.LANCZOS).filter(ImageFilter.GaussianBlur(5))
g = Image.new('RGBA', (512, 512), (255, 255, 255, 0)); g.putalpha(glow); g.save(f'{out}/gccon_light.png')
