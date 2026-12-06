"""Builds ps4/vm/assets/ui-png/menu_juego.png: the texture atlas of PPsuperIA2's in-game menu
(L3 + R3) for the main emulator. The menu is drawn by the emulator's Lua sprites (see
ps4/vm/MainEmuLauncher.cpp, MenuLua), which cut these regions out of the atlas:

  panel      (0, 0)     1100 x 760   frame, header, the five rows and the footer
  selected   (0, 770 + i * 100)  1020 x 96   row i (0-4) of the panel, highlighted
  values     (col * 270, 1280 + row * 60)  260 x 56, in VALUES order, on the panel colour
  values     (col * 270, 1400 + row * 60)  the same on the highlighted row

Everything is opaque: the emulator may draw sprites without alpha blending.

python3 make_atlas.py <Gontserrat-Regular.ttf> <out.png>
"""
import sys
from PIL import Image, ImageDraw, ImageFont

FONT = sys.argv[1] if len(sys.argv) > 1 else 'Gontserrat-Regular.ttf'
OUT = sys.argv[2] if len(sys.argv) > 2 else 'menu_juego.png'
S = 2  # drawn at 2x, then reduced for smooth edges
W, H = 1100, 1520

ROWS = [
    ('Continuar', 'Vuelve al juego (también con Círculo o L3 + R3)'),
    ('Formato de imagen', 'Pantalla completa 16:9 o la imagen original 4:3'),
    ('Velocidad', 'Rápida y Máxima aceleran el juego, por ejemplo en escenas lentas'),
    ('Trucos', 'Activa o pausa los trucos que elegiste en la biblioteca'),
    ('Salir del juego', 'Cierra PPsuperIA2: ábrelo otra vez para volver a la biblioteca'),
]
VALUES = ['16:9', '4:3', 'Normal', 'Rápida', 'Máxima', 'Activados', 'En pausa', 'Sin trucos']

RED = (255, 45, 58)
WHITE = (246, 238, 238)
MUTED = (201, 165, 168)


def font(px):
    return ImageFont.truetype(FONT, px * S)


img = Image.new('RGBA', (W * S, H * S), (0, 0, 0, 0))
d = ImageDraw.Draw(img)


def rr(box, radius, **kw):
    x0, y0, x1, y1 = box
    d.rounded_rectangle([x0 * S, y0 * S, x1 * S, y1 * S], radius * S, **kw)


def text(x, y, value, px, fill, anchor='la'):
    d.text((x * S, y * S), value, font=font(px), fill=fill, anchor=anchor)


def glyph_cross(cx, cy, color):
    d.ellipse([(cx - 15) * S, (cy - 15) * S, (cx + 15) * S, (cy + 15) * S], outline=color, width=2 * S)
    for a, b in (((-6, -6), (6, 6)), ((6, -6), (-6, 6))):
        d.line([(cx + a[0]) * S, (cy + a[1]) * S, (cx + b[0]) * S, (cy + b[1]) * S], fill=color, width=3 * S)


def glyph_circle(cx, cy, color):
    d.ellipse([(cx - 15) * S, (cy - 15) * S, (cx + 15) * S, (cy + 15) * S], outline=color, width=2 * S)
    d.ellipse([(cx - 7) * S, (cy - 7) * S, (cx + 7) * S, (cy + 7) * S], outline=color, width=3 * S)


def dpad(cx, cy, vertical, color):
    # two small arrows (up/down or left/right)
    if vertical:
        d.polygon([((cx) * S, (cy - 15) * S), ((cx - 8) * S, (cy - 4) * S), ((cx + 8) * S, (cy - 4) * S)], fill=color)
        d.polygon([((cx) * S, (cy + 15) * S), ((cx - 8) * S, (cy + 4) * S), ((cx + 8) * S, (cy + 4) * S)], fill=color)
    else:
        d.polygon([((cx - 15) * S, cy * S), ((cx - 4) * S, (cy - 8) * S), ((cx - 4) * S, (cy + 8) * S)], fill=color)
        d.polygon([((cx + 15) * S, cy * S), ((cx + 4) * S, (cy - 8) * S), ((cx + 4) * S, (cy + 8) * S)], fill=color)


# ---- panel -------------------------------------------------------------------------------
PANEL = (16, 3, 6, 255)
rr((0, 0, 1100, 760), 26, fill=PANEL, outline=(255, 45, 58, 255), width=3 * S)
rr((3, 3, 1097, 118), 24, fill=(44, 7, 12, 255))
d.rectangle([3 * S, 90 * S, 1097 * S, 118 * S], fill=(44, 7, 12, 255))
d.line([0, 118 * S, 1100 * S, 118 * S], fill=(255, 45, 58, 150), width=2 * S)
text(50, 30, 'PPsuperIA2', 20, RED)
text(50, 56, 'Menú del juego', 40, WHITE)
# "L3 + R3" chip on the right of the header
rr((880, 44, 1050, 88), 22, outline=(255, 255, 255, 150), width=2 * S)
text(965, 66, 'L3 + R3', 20, WHITE, 'mm')
for i, (label, help_text) in enumerate(ROWS):
    y = 140 + i * 104
    cy = y + 44
    d.ellipse([46 * S, (cy - 24) * S, 94 * S, (cy + 24) * S], fill=(70, 14, 20, 255), outline=(155, 54, 60, 255), width=2 * S)
    if i == 0:  # play triangle
        d.polygon([(63 * S, (cy - 11) * S), (63 * S, (cy + 11) * S), (82 * S, cy * S)], fill=WHITE)
    elif i == 1:  # screen
        rr((56, cy - 11, 84, cy + 11), 3, outline=WHITE, width=2 * S)
    elif i == 2:  # fast forward
        for ox in (56, 70):
            d.polygon([(ox * S, (cy - 10) * S), (ox * S, (cy + 10) * S), ((ox + 14) * S, cy * S)], fill=WHITE)
    elif i == 3:  # star
        import math
        pts = []
        for k in range(10):
            r = 13 if k % 2 == 0 else 5.5
            a = -math.pi / 2 + k * math.pi / 5
            pts.append(((70 + math.cos(a) * r) * S, (cy + math.sin(a) * r) * S))
        d.polygon(pts, fill=WHITE)
    else:  # arrow back
        d.line([58 * S, cy * S, 82 * S, cy * S], fill=WHITE, width=3 * S)
        d.line([58 * S, cy * S, 68 * S, (cy - 9) * S], fill=WHITE, width=3 * S)
        d.line([58 * S, cy * S, 68 * S, (cy + 9) * S], fill=WHITE, width=3 * S)
    text(116, y + 12, label, 30, WHITE)
    text(116, y + 54, help_text, 19, MUTED)
d.line([40 * S, 660 * S, 1060 * S, 660 * S], fill=(255, 45, 58, 70), width=1 * S)
x = 50
dpad(x + 12, 692, True, WHITE); text(x + 36, 692, 'Elegir', 19, WHITE, 'lm'); x += 140
dpad(x + 12, 692, False, WHITE); text(x + 36, 692, 'Cambiar', 19, WHITE, 'lm'); x += 160
glyph_cross(x + 15, 692, (127, 181, 255)); text(x + 40, 692, 'Aceptar', 19, WHITE, 'lm'); x += 160
glyph_circle(x + 15, 692, (255, 123, 138)); text(x + 40, 692, 'Volver al juego', 19, WHITE, 'lm')
text(50, 734, 'El juego sigue en marcha mientras ves este menú: si hace falta, páusalo antes.', 16, MUTED, 'lm')

# ---- selected rows: the panel's row with the highlight on it (opaque) -----------------------
HIGHLIGHT = (255, 45, 58, 60)
for i in range(len(ROWS)):
    y = 136 + i * 104
    strip = img.crop((40 * S, y * S, 1060 * S, (y + 96) * S))
    over = Image.new('RGBA', strip.size, (0, 0, 0, 0))
    od = ImageDraw.Draw(over)
    od.rounded_rectangle([0, 0, strip.size[0] - 1, strip.size[1] - 1], 16 * S, fill=HIGHLIGHT, outline=(255, 45, 58, 255), width=3 * S)
    strip = Image.alpha_composite(strip, over)
    img.paste(strip, (0, (770 + i * 100) * S))

# ---- values, on the panel colour and on the highlighted row ---------------------------------
on_highlight = Image.alpha_composite(Image.new('RGBA', (1, 1), PANEL), Image.new('RGBA', (1, 1), HIGHLIGHT)).getpixel((0, 0))
for base, background in ((1280, PANEL), (1400, on_highlight)):
    for n, value in enumerate(VALUES):
        col, row = n % 4, n // 4
        x0, y0 = col * 270, base + row * 60
        d.rectangle([x0 * S, y0 * S, (x0 + 260) * S - 1, (y0 + 56) * S - 1], fill=background)
        grey = value == 'Sin trucos'
        rr((x0, y0, x0 + 260, y0 + 56), 28, fill=(90, 70, 72, 255) if grey else (255, 45, 58, 255))
        if not grey:
            d.polygon([((x0 + 18) * S, (y0 + 28) * S), ((x0 + 30) * S, (y0 + 19) * S), ((x0 + 30) * S, (y0 + 37) * S)], fill=WHITE)
            d.polygon([((x0 + 242) * S, (y0 + 28) * S), ((x0 + 230) * S, (y0 + 19) * S), ((x0 + 230) * S, (y0 + 37) * S)], fill=WHITE)
        text(x0 + 130, y0 + 28, value, 23, WHITE, 'mm')

img = img.resize((W, H), Image.LANCZOS)
# Opaque everywhere (the panel's corners take the panel colour).
img = Image.alpha_composite(Image.new('RGBA', img.size, PANEL), img)
img.save(OUT, optimize=True)
print('wrote', OUT, img.size)
