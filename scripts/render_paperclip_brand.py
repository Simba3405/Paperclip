"""Regenerate the Paperclip Windows icon and PNG assets (requires Pillow)."""
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter

ROOT = Path(__file__).resolve().parents[1] / 'assets' / 'branding'
SIZE = 1024


def curve(start, a, b, end):
    for i in range(1, 65):
        t = i / 64
        u = 1 - t
        yield tuple(u**3 * s + 3*u*u*t*p + 3*u*t*t*q + t**3*r
                    for s, p, q, r in zip(start, a, b, end))


def mask(points, width):
    image = Image.new('L', (SIZE, SIZE))
    pen = ImageDraw.Draw(image)
    pen.line(points, width=width, fill=255, joint='curve')
    half = width / 2
    for x, y in (points[0], points[-1]):
        pen.ellipse((x-half, y-half, x+half, y+half), fill=255)
    return image


# Single continuous wire, drawn upright and then tilted about its visual center.
outline = [(45, 53), (45, 23)]
outline += list(curve(outline[-1], (45, 7), (21, 7), (21, 23)))
outline += [(21, 53)]
outline += list(curve(outline[-1], (21, 64), (37, 64), (37, 53)))
outline += [(37, 26)]
outline += list(curve(outline[-1], (37, 20), (29, 20), (29, 26)))
outline += [(29, 51)]
points = [(SIZE / 2 + (0.7071 * (x - 33) + 0.7071 * (y - 36)) * 17,
           SIZE / 2 + (-0.7071 * (x - 33) + 0.7071 * (y - 36)) * 17)
          for x, y in outline]
base = Image.new('RGBA', (SIZE, SIZE))
shadow = Image.new('RGBA', (SIZE, SIZE), (23, 31, 33, 0))
shadow.putalpha(mask([(x + 10, y + 17) for x, y in points], 99)
                .filter(ImageFilter.GaussianBlur(13)).point(lambda v: v * 45 // 100))
base.alpha_composite(shadow)
for color, width, dx, dy in [((44, 56, 60), 104, 0, 0),
                             ((105, 121, 126), 88, -2, -2),
                             ((166, 181, 185), 58, -5, -6),
                             ((225, 234, 234), 24, -15, -15)]:
    metal = Image.new('RGBA', (SIZE, SIZE), (*color, 0))
    metal.putalpha(mask([(x + dx, y + dy) for x, y in points], width))
    base.alpha_composite(metal)
base.save(ROOT / 'logo_1024.png')
base.resize((512, 512), Image.Resampling.LANCZOS).save(ROOT / 'logo.png')
icon = base.resize((256, 256), Image.Resampling.LANCZOS)
icon.save(ROOT / 'logo_256.png')
icon.save(ROOT / 'logo.ico', sizes=[(n, n) for n in (16, 20, 24, 32, 40, 48, 64, 128, 256)])
