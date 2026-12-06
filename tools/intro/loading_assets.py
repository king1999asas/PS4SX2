# Loading screen assets for PPsuperIA2: red background with the name, and four original
# white line drawings for the carousel (console, console open with disc, disc, gamepad).
import sys, math
sys.argv = ['x', '/tmp/_u4', '1']
import numpy as np
from PIL import Image, ImageDraw, ImageFilter
import intro2 as I

OUT = '/home/claude/intro_gen/loading'

# ---- background 1920x1080
bg = I.BACKGROUND.convert('RGB').resize((1920, 1080), Image.LANCZOS).convert('RGBA')
logo = I.LOGO
glow = I.LOGO_GLOW
scale = 980 / logo.width
lg = logo.resize((int(logo.width * scale), int(logo.height * scale)), Image.LANCZOS)
gl = glow.resize(lg.size, Image.BILINEAR)
pos = ((1920 - lg.width) // 2, 300 - lg.height // 2)
bg = I.add(bg, Image.new('RGBA', bg.size, (0, 0, 0, 0)))
layer = Image.new('RGBA', bg.size, (0, 0, 0, 0)); layer.paste(gl, pos, gl)
bg = I.add(bg, layer)
bg.alpha_composite(lg, pos)
bg.convert('RGB').save(f'{OUT}/loading_fondo.png', optimize=True)

# ---- line art helpers
SS = 2
def canvas():
    return Image.new('RGBA', (512 * SS, 512 * SS), (0, 0, 0, 0))
WHITE = (255, 255, 255, 255)
LW = int(9 * SS)

def fit(points_list, margin=40):
    xs = [x for pts in points_list for x, y in pts]; ys = [y for pts in points_list for x, y in pts]
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    s = (512 - 2 * margin) * SS / max(x1 - x0, y1 - y0)
    ox = (512 * SS - (x1 - x0) * s) / 2 - x0 * s
    oy = (512 * SS - (y1 - y0) * s) / 2 - y0 * s
    return lambda pts: [(x * s + ox, y * s + oy) for x, y in pts]

def poly(d, pts, closed=True, w=LW):
    if closed:
        pts = list(pts) + [pts[0]]
    d.line(pts, fill=WHITE, width=w, joint='curve')

def finish(img, name):
    img.resize((512, 512), Image.LANCZOS).save(f'{OUT}/{name}.png', optimize=True)

def console(lid_open):
    P = lambda pts: [(x / I.S, y / I.S) for x, y in I.projs(pts, 0)]
    top = P(I.rounded_rect(I.HX, I.HZ, I.RAD, 0.0))
    bot = P(I.rounded_rect(I.HX, I.HZ, I.RAD, -I.THICK))
    sil = I.hull(top + bot)
    ang = math.radians(100) if lid_open else 0.0
    lid = P([I.lid_point(p, ang) for p in I.circle(I.LID_C, I.LID_R, 4.0, 96)])
    groups = [sil, top, lid]
    T = fit(groups)
    img = canvas(); d = ImageDraw.Draw(img)
    poly(d, T(sil))
    poly(d, T(top), w=int(LW * 0.7))
    seam = [p for p, w in zip(P(I.rounded_rect(I.HX, I.HZ, I.RAD, -I.THICK * 0.62)), I.rounded_rect(I.HX, I.HZ, I.RAD, 0)) if w[2] > -I.HZ * 0.2]
    seam.sort(key=lambda p: p[0])
    d.line(T(seam), fill=WHITE, width=int(LW * 0.5))
    for i in range(5):
        z = -90 + i * 30
        d.line(T(P([(-235, 0.5, z), (-125, 0.5, z)])), fill=WHITE, width=int(LW * 0.55))
    poly(d, T(P(I.circle((-178, 0.5, 132), 20, 0.5, 40))), w=int(LW * 0.6))
    if lid_open:
        poly(d, T(P(I.circle(I.LID_C, I.LID_R, 0.0, 96))), w=int(LW * 0.7))
        disc = T(P(I.circle(I.LID_C, 120, -I.WELL_D + 12, 96)))
        poly(d, disc, w=int(LW * 0.7))
        poly(d, T(P(I.circle(I.LID_C, 30, -I.WELL_D + 12, 48))), w=int(LW * 0.6))
        poly(d, T(lid))
        poly(d, T(P([I.lid_point(p, ang) for p in I.circle(I.LID_C, I.LID_R - 40, 4.0, 96)])), w=int(LW * 0.5))
    else:
        poly(d, T(P(I.circle(I.LID_C, I.RING_R, 0.6, 128))), w=int(LW * 0.6))
        poly(d, T(lid), w=int(LW * 0.7))
        poly(d, T(P(I.circle(I.LID_C, 10, 4.3, 32))), w=int(LW * 0.5))
    return img

finish(console(False), 'loading_carousel_1')
finish(console(True), 'loading_carousel_2')

# disc: front view with tracks and a light arc
img = canvas(); d = ImageDraw.Draw(img); c = 256 * SS
for r, w in ((210, LW), (78, int(LW * 0.6)), (34, int(LW * 0.6))):
    d.ellipse([c - r * SS, c - r * SS, c + r * SS, c + r * SS], outline=WHITE, width=w)
for r0, a0, a1 in ((175, 200, 250), (150, 210, 240), (175, 20, 70)):
    d.arc([c - r0 * SS, c - r0 * SS, c + r0 * SS, c + r0 * SS], a0, a1, fill=WHITE, width=int(LW * 0.5))
finish(img, 'loading_carousel_3')

# gamepad: generic shape with two grips, cross pad, four round buttons, two sticks
img = canvas(); d = ImageDraw.Draw(img)
def pt(x, y):
    return (x * SS, y * SS)
body = []
for a in np.linspace(math.pi, 2 * math.pi, 40):          # top edge (arc)
    body.append((256 + 205 * math.cos(a), 205 + 45 * math.sin(a)))
for a in np.linspace(0, math.pi * 0.62, 30):             # right grip
    body.append((385 + 85 * math.cos(a - 0.15), 300 + 105 * math.sin(a - 0.15)))
body.append((300, 330)); body.append((212, 330))
for a in np.linspace(math.pi * 0.38, math.pi, 30):       # left grip
    body.append((127 + 85 * math.cos(a + 0.15), 300 + 105 * math.sin(a + 0.15)))
poly(d, [pt(x, y) for x, y in body])
# cross pad
cx, cy, a, b = 145, 228, 34, 11
cross = [(cx - b, cy - a), (cx + b, cy - a), (cx + b, cy - b), (cx + a, cy - b), (cx + a, cy + b), (cx + b, cy + b), (cx + b, cy + a),
         (cx - b, cy + a), (cx - b, cy + b), (cx - a, cy + b), (cx - a, cy - b), (cx - b, cy - b)]
poly(d, [pt(x, y) for x, y in cross], w=int(LW * 0.6))
for (bx, by) in ((367, 196), (367, 260), (335, 228), (399, 228)):
    d.ellipse([pt(bx - 15, by - 15), pt(bx + 15, by + 15)], outline=WHITE, width=int(LW * 0.6))
for (sx, sy) in ((206, 290), (306, 290)):
    d.ellipse([pt(sx - 28, sy - 28), pt(sx + 28, sy + 28)], outline=WHITE, width=int(LW * 0.6))
    d.ellipse([pt(sx - 12, sy - 12), pt(sx + 12, sy + 12)], outline=WHITE, width=int(LW * 0.5))
finish(img, 'loading_carousel_4')

# preview
prev = Image.open(f'{OUT}/loading_fondo.png').convert('RGBA').resize((960, 540))
for k in range(4):
    a = Image.open(f'{OUT}/loading_carousel_{k + 1}.png').resize((110, 110))
    prev.alpha_composite(a, (20 + k * 250 + 60, 238))
dd = ImageDraw.Draw(prev)
dd.rounded_rectangle([315, 374, 645, 381], radius=3, fill=(35, 5, 7), outline=(143, 49, 51))
dd.rounded_rectangle([316, 375, 316 + 200, 380], radius=3, fill=(255, 40, 30))
prev.convert('RGB').save('/tmp/loading_prev.png')
print('ok')
