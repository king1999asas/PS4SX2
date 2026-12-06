# Startup intro for PPsuperIA2: an original console opens its tray, takes a disc,
# closes, boots, reopens and the name rises out of the light.
# Output: frame_NNN.jpg (1280x720), audio_s16le_48k_stereo.pcm, manifest.txt
import math, os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont, ImageChops

W, H = 1280, 720
S = 2                      # supersampling
FPS = 30
DURATION = 8.0
FRAMES = int(DURATION * FPS)
OUT = sys.argv[1] if len(sys.argv) > 1 else 'out'
ONLY = [int(x) for x in sys.argv[2].split(',')] if len(sys.argv) > 2 else None
os.makedirs(OUT, exist_ok=True)

FONT_DIR = '/usr/share/fonts/truetype/google-fonts/ofl/montserrat/'

def font(size, style):
    f = ImageFont.truetype(FONT_DIR + ('Montserrat-Italic[wght].ttf' if 'Italic' in style else 'Montserrat[wght].ttf'), int(size * S))
    f.set_variation_by_name(style)
    return f

def clamp(x, a=0.0, b=1.0):
    return max(a, min(b, x))

def seg(t, a, b):
    return clamp((t - a) / (b - a))

def ease_in_out(x):
    return 3 * x * x - 2 * x * x * x

def ease_out(x):
    return 1 - (1 - x) ** 3

def ease_in(x):
    return x ** 3

def ease_out_back(x, s=1.4):
    x -= 1
    return x * x * ((s + 1) * x + s) + 1

def P(*v):
    return tuple(int(round(c * S)) for c in v)

def glow(img, radius, strength=1.0):
    """Blur an RGBA layer at quarter resolution and return it brightened."""
    small = img.resize((img.width // 4, img.height // 4), Image.BILINEAR)
    small = small.filter(ImageFilter.GaussianBlur(radius * S / 4))
    big = small.resize(img.size, Image.BILINEAR)
    if strength != 1.0:
        a = np.asarray(big).astype(np.float32)
        a[..., 3] = np.clip(a[..., 3] * strength, 0, 255)
        big = Image.fromarray(a.astype(np.uint8), 'RGBA')
    return big

def add(base, layer):
    """Additive blend of an RGBA layer onto an RGB(A) base."""
    b = np.asarray(base).astype(np.float32)
    l = np.asarray(layer).astype(np.float32)
    alpha = l[..., 3:4] / 255.0
    b[..., :3] = np.clip(b[..., :3] + l[..., :3] * alpha, 0, 255)
    return Image.fromarray(b.astype(np.uint8), base.mode)

# ---------------------------------------------------------------- static layers
rng = np.random.default_rng(7)

def make_background():
    yy, xx = np.mgrid[0:H * S, 0:W * S].astype(np.float32) / S
    d = np.sqrt(((xx - 640) / 900) ** 2 + ((yy - 360) / 560) ** 2)
    c0 = np.array([22, 34, 70], np.float32)
    c1 = np.array([2, 3, 9], np.float32)
    k = np.clip(d, 0, 1)[..., None] ** 1.2
    img = c0 * (1 - k) + c1 * k
    # floor below the horizon, a touch lighter, with a perspective grid
    horizon = 512.0
    floor = yy > horizon
    depth = np.where(floor, (yy - horizon) / (H - horizon), 0)
    img[floor] *= (0.9 + 0.25 * depth[floor])[..., None]
    grid = np.zeros_like(xx)
    # lines converging to a vanishing point
    vx, vy = 640.0, 430.0
    ang = np.arctan2(yy - vy, xx - vx)
    lines = np.abs(np.sin(ang * 26)) < 0.012 + 0.0 * depth
    grid[floor & lines] = 1
    # horizontal lines spaced by perspective
    z = 1.0 / np.maximum(depth, 1e-3)
    hl = np.abs(np.sin(z * 6.0)) < 0.06 * depth + 0.02
    grid[floor & hl] = 1
    fade = np.clip(depth * 1.6, 0, 1) * np.clip(1 - np.abs(xx - 640) / 700, 0, 1)
    img += (grid * fade * 0.35)[..., None] * np.array([40, 150, 255], np.float32)
    return Image.fromarray(np.clip(img, 0, 255).astype(np.uint8), 'RGB').convert('RGBA')

BACKGROUND = make_background()

# Console geometry (1x units)
FX0, FX1, FY0, FY1 = 290, 990, 380, 500          # front face
TX0, TX1, TY = 340, 940, 334                      # top face back edge
SLOT_X0, SLOT_X1, SLOT_Y = 380, 760, 414          # tray slot (centre line)
POWER = (902, 440)
STRIP_Y = 487

def vertical_gradient(w, h, top, bottom):
    t = np.linspace(0, 1, h, dtype=np.float32)[:, None, None]
    a = np.array(top, np.float32) * (1 - t) + np.array(bottom, np.float32) * t
    return np.repeat(a, w, axis=1)

def make_console():
    img = Image.new('RGBA', (W * S, H * S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    # top face (trapezoid), lighter, gradient front->back
    top = Image.new('RGBA', img.size, (0, 0, 0, 0))
    mask = Image.new('L', img.size, 0)
    ImageDraw.Draw(mask).polygon([P(TX0, TY), P(TX1, TY), P(FX1 - 4, FY0), P(FX0 + 4, FY0)], fill=255)
    grad = vertical_gradient(W * S, H * S, (30, 34, 44, 255), (52, 58, 72, 255))
    top = Image.fromarray(grad.astype(np.uint8), 'RGBA')
    img.paste(top, (0, 0), mask)
    # subtle groove across the top face
    d.line([P(TX0 + 60, TY + 22), P(TX1 - 60, TY + 22)], fill=(20, 23, 30, 255), width=S * 2)
    d.line([P(TX0 + 60, TY + 24), P(TX1 - 60, TY + 24)], fill=(70, 78, 96, 255), width=S)
    # front face, rounded, vertical gradient
    fmask = Image.new('L', img.size, 0)
    ImageDraw.Draw(fmask).rounded_rectangle([P(FX0, FY0), P(FX1, FY1)], radius=14 * S, fill=255)
    fgrad = vertical_gradient(W * S, H * S, (40, 44, 56, 255), (16, 18, 24, 255))
    img.paste(Image.fromarray(fgrad.astype(np.uint8), 'RGBA'), (0, 0), fmask)
    # bright edge where top meets front
    d.line([P(FX0 + 10, FY0 + 1), P(FX1 - 10, FY0 + 1)], fill=(120, 132, 156, 255), width=S * 2)
    # tray slot
    d.rounded_rectangle([P(SLOT_X0, SLOT_Y - 5), P(SLOT_X1, SLOT_Y + 5)], radius=4 * S, fill=(6, 7, 10, 255))
    d.line([P(SLOT_X0 + 4, SLOT_Y + 6), P(SLOT_X1 - 4, SLOT_Y + 6)], fill=(70, 78, 96, 255), width=S)
    # eject button
    d.rounded_rectangle([P(782, SLOT_Y - 6), P(816, SLOT_Y + 6)], radius=6 * S, fill=(28, 31, 40, 255), outline=(78, 86, 104, 255), width=S)
    d.polygon([P(793, SLOT_Y + 2), P(805, SLOT_Y + 2), P(799, SLOT_Y - 3)], fill=(150, 160, 180, 255))
    # vents
    for i in range(6):
        y = 430 + i * 9
        d.rounded_rectangle([P(380, y), P(520, y + 3)], radius=S, fill=(12, 14, 19, 255))
    # power button base
    cx, cy = POWER
    d.ellipse([P(cx - 19, cy - 19), P(cx + 19, cy + 19)], fill=(20, 22, 29, 255), outline=(85, 94, 112, 255), width=S)
    d.ellipse([P(cx - 12, cy - 12), P(cx + 12, cy + 12)], fill=(32, 35, 45, 255))
    # light strip housing
    d.rounded_rectangle([P(FX0 + 24, STRIP_Y - 2), P(FX1 - 24, STRIP_Y + 2)], radius=2 * S, fill=(10, 12, 16, 255))
    # side highlight
    d.line([P(FX1 - 1, FY0 + 14), P(FX1 - 1, FY1 - 14)], fill=(70, 78, 96, 255), width=S)
    return img

CONSOLE = make_console()

def shadow_layer():
    img = Image.new('RGBA', (W * S, H * S), (0, 0, 0, 0))
    ImageDraw.Draw(img).ellipse([P(250, 495), P(1030, 535)], fill=(0, 0, 0, 200))
    return img.filter(ImageFilter.GaussianBlur(14 * S))

SHADOW = shadow_layer()

def rounded_text(draw, xy, text, fnt, fill):
    draw.text(xy, text, font=fnt, fill=fill)

# Logo pre-render: "PPsuper" silver + "IA2" cyan, black italic, with tagline
def make_logo():
    f = font(118, 'Black Italic')
    parts = [('PPsuper', 'silver'), ('IA2', 'cyan')]
    widths = [f.getbbox(p)[2] - f.getbbox(p)[0] for p, _ in parts]
    total = sum(widths) + int(6 * S)
    hgt = f.getbbox('PPsuperIA2')[3] + int(30 * S)
    pad = int(60 * S)
    img = Image.new('RGBA', (total + 2 * pad, hgt + 2 * pad), (0, 0, 0, 0))
    x = pad
    for (text, kind), w in zip(parts, widths):
        mask = Image.new('L', img.size, 0)
        ImageDraw.Draw(mask).text((x - f.getbbox(text)[0], pad), text, font=f, fill=255)
        hh = img.size[1]
        t = np.linspace(0, 1, hh, dtype=np.float32)[:, None]
        if kind == 'silver':
            top, mid, bot = np.array([255, 255, 255]), np.array([196, 206, 224]), np.array([120, 132, 160])
        else:
            top, mid, bot = np.array([170, 250, 255]), np.array([40, 190, 255]), np.array([90, 70, 255])
        col = np.where(t < 0.55, top * (1 - t / 0.55) + mid * (t / 0.55), mid * (1 - (t - 0.55) / 0.45) + bot * ((t - 0.55) / 0.45))
        col = np.repeat(col[:, None, :], img.size[0], axis=1)
        rgba = np.dstack([col, np.asarray(mask, np.float32)]).astype(np.uint8)
        img = Image.alpha_composite(img, Image.fromarray(rgba, 'RGBA'))
        x += w + int(6 * S)
    # tagline
    ft = font(20, 'SemiBold')
    tag = 'E M U L A D O R   D E   P S 2'
    tw = ft.getbbox(tag)[2]
    d = ImageDraw.Draw(img)
    d.text(((img.size[0] - tw) // 2, pad + int(150 * S) - int(12 * S)), tag, font=ft, fill=(170, 200, 235, 230))
    return img

LOGO = make_logo()

def tinted(img, rgb):
    a = np.asarray(img).astype(np.float32)
    out = np.zeros_like(a)
    out[..., :3] = np.array(rgb, np.float32)
    out[..., 3] = a[..., 3]
    return Image.fromarray(out.astype(np.uint8), 'RGBA')

LOGO_GLOW = glow(tinted(LOGO, (40, 170, 255)), 14, 1.6)

PARTICLES = [(rng.uniform(0, W), rng.uniform(0, H), rng.uniform(0.6, 2.2), rng.uniform(4, 18), rng.uniform(0, 6.28)) for _ in range(140)]
BURST = [(rng.uniform(0, 6.28), rng.uniform(80, 520), rng.uniform(1.0, 2.6), rng.uniform(0.6, 1.4)) for _ in range(160)]

# ---------------------------------------------------------------- disc
def disc_image(rx, ry, spin, alpha=1.0):
    """Iridescent disc seen at an angle: ellipse rx x ry (1x units)."""
    rxs, rys = max(2, int(rx * S)), max(2, int(ry * S))
    yy, xx = np.mgrid[-rys:rys + 1, -rxs:rxs + 1].astype(np.float32)
    u = xx / rxs
    v = yy / rys
    r = np.sqrt(u * u + v * v)
    ang = np.arctan2(v, u)
    inside = (r <= 1.0) & (r >= 0.13)
    # rainbow sheen: two-lobed conic hue around the centre, rotating with spin
    hue = (np.sin(2 * (ang + spin)) * 0.5 + 0.5)
    h6 = (hue * 0.8 + r * 0.25 + spin * 0.05) % 1.0 * 6
    i = np.floor(h6).astype(int) % 6
    f = h6 - np.floor(h6)
    q, t_ = 1 - f, f
    rgb = np.zeros(u.shape + (3,), np.float32)
    for k, (cr, cg, cb) in enumerate([(1, t_, 0), (q, 1, 0), (0, 1, t_), (0, q, 1), (t_, 0, 1), (1, 0, q)]):
        m = i == k
        rgb[m, 0] = (cr if np.isscalar(cr) else cr[m])
        rgb[m, 1] = (cg if np.isscalar(cg) else cg[m])
        rgb[m, 2] = (cb if np.isscalar(cb) else cb[m])
    base = np.array([196, 204, 218], np.float32)
    sheen = (np.abs(np.cos(ang + spin * 1.3)) ** 6) * 0.9
    col = base * (0.75 + 0.25 * r[..., None]) + rgb * 150 * (0.35 + 0.65 * sheen[..., None]) * (r[..., None] > 0.36)
    hub = (r < 0.36)
    col[hub] = np.array([150, 160, 176]) * (0.8 + 0.4 * (r[hub][..., None] / 0.36))
    ring = (r > 0.33) & (r < 0.37)
    col[ring] = np.array([90, 98, 112])
    edge = r > 0.985
    col[edge] = np.array([110, 118, 132])
    a = inside.astype(np.float32) * 255 * alpha
    # anti-alias outer edge
    a = np.where((r > 0.97) & (r <= 1.0), a * (1.0 - (r - 0.97) / 0.03), a)
    img = np.dstack([np.clip(col, 0, 255), a]).astype(np.uint8)
    return Image.fromarray(img, 'RGBA')

# ---------------------------------------------------------------- timeline
def tray_open(t):
    if t < 0.7:
        return 0.0
    if t < 1.5:
        return ease_out(seg(t, 0.7, 1.5))
    if t < 2.6:
        return 1.0
    if t < 3.3:
        return 1.0 - ease_in_out(seg(t, 2.6, 3.3))
    if t < 4.2:
        return 0.0
    if t < 4.9:
        return 0.55 * ease_out(seg(t, 4.2, 4.9))
    return 0.55

def tray_geom(o):
    depth = 92 * o
    spread = 26 * o
    top_y = SLOT_Y + 3
    bot_y = top_y + depth
    return (SLOT_X0 + 4, top_y), (SLOT_X1 - 4, top_y), (SLOT_X1 - 4 + spread, bot_y), (SLOT_X0 + 4 - spread, bot_y)

def draw_tray(layer, o, inner_light=0.0):
    if o <= 0.001:
        return
    d = ImageDraw.Draw(layer)
    a, b, c, e = tray_geom(o)
    d.polygon([P(*a), P(*b), P(*c), P(*e)], fill=(44, 49, 62, 255))
    # recess
    cx = (a[0] + b[0]) / 2
    cy = (a[1] + c[1]) / 2
    rx = 150 + 10 * o
    ry = max(1, (c[1] - a[1]) * 0.36)
    d.ellipse([P(cx - rx, cy - ry), P(cx + rx, cy + ry)], fill=(30, 34, 44, 255), outline=(64, 72, 90, 255), width=S)
    # tray front lip
    lip = 10 * min(1.0, o * 3)
    d.polygon([P(*e), P(*c), P(c[0], c[1] + lip), P(e[0], e[1] + lip)], fill=(22, 25, 32, 255))
    d.line([P(*e), P(*c)], fill=(110, 122, 146, 255), width=S)
    return cx, cy, rx, ry

def frame(n):
    t = n / FPS
    img = BACKGROUND.copy()

    # camera: slow push-in, then console sinks for the reveal
    fade_in = ease_out(seg(t, 0.0, 0.8))
    reveal = ease_in_out(seg(t, 4.75, 5.9))
    sink = 70 * reveal
    dim = 1.0 - 0.6 * reveal

    # ambient particles
    pl = Image.new('RGBA', img.size, (0, 0, 0, 0))
    pd = ImageDraw.Draw(pl)
    for (x, y, r, sp, ph) in PARTICLES:
        yy = (y - sp * t * 3) % H
        tw = 0.5 + 0.5 * math.sin(ph + t * 2.2)
        al = int(90 * tw * fade_in)
        pd.ellipse([P(x - r, yy - r), P(x + r, yy + r)], fill=(120, 190, 255, al))
    img = add(img, pl)

    # console layer (body + tray + disc), drawn on its own canvas then shifted
    con = Image.alpha_composite(SHADOW, CONSOLE)
    o = tray_open(t)
    dl = ImageDraw.Draw(con)

    # boot lights
    boot = ease_out(seg(t, 3.3, 4.1))
    standby = 0.35 + 0.15 * math.sin(t * 4)
    lights = Image.new('RGBA', con.size, (0, 0, 0, 0))
    ld = ImageDraw.Draw(lights)
    cx, cy = POWER
    ring = (int(255 * (1 - boot) + 40 * boot), int(60 * (1 - boot) + 200 * boot), int(40 * (1 - boot) + 255 * boot), int(255 * max(standby * (1 - boot), boot)))
    ld.ellipse([P(cx - 15, cy - 15), P(cx + 15, cy + 15)], outline=ring, width=3 * S)
    # light strip fills left->right while booting
    fill_to = FX0 + 26 + (FX1 - FX0 - 52) * boot
    if boot > 0:
        ld.rounded_rectangle([P(FX0 + 26, STRIP_Y - 1), P(fill_to, STRIP_Y + 1)], radius=S, fill=(60, 200, 255, 255))
    con = Image.alpha_composite(con, lights)
    con = add(con, glow(lights, 10, 2.2))

    # specular sweep across the front at boot
    if 3.4 < t < 4.4:
        k = seg(t, 3.4, 4.4)
        sx = FX0 - 200 + (FX1 - FX0 + 400) * k
        sw = Image.new('RGBA', con.size, (0, 0, 0, 0))
        ImageDraw.Draw(sw).polygon([P(sx, FY0), P(sx + 60, FY0), P(sx + 20, FY1), P(sx - 40, FY1)], fill=(255, 255, 255, 70))
        m = Image.new('L', con.size, 0)
        ImageDraw.Draw(m).rounded_rectangle([P(FX0, FY0), P(FX1, FY1)], radius=14 * S, fill=255)
        sw.putalpha(ImageChops.multiply(sw.getchannel('A'), m))
        con = add(con, sw.filter(ImageFilter.GaussianBlur(6 * S)))

    # tray + disc (clipped to below the slot once the disc is on the tray)
    tray_layer = Image.new('RGBA', con.size, (0, 0, 0, 0))
    geo = draw_tray(tray_layer, o)
    disc_landed = t >= 2.5
    if geo and disc_landed and t < 4.2:
        tcx, tcy, trx, try_ = geo
        dimg = disc_image(trx - 12, max(2, try_ - 3), spin=t * 0.6)
        tray_layer.alpha_composite(dimg, (int(tcx * S - dimg.width / 2), int(tcy * S - dimg.height / 2)))
    if o > 0:
        clip = Image.new('L', con.size, 0)
        ImageDraw.Draw(clip).rectangle([P(0, SLOT_Y + 2), P(W, H)], fill=255)
        tray_layer.putalpha(ImageChops.multiply(tray_layer.getchannel('A'), clip))
        con = Image.alpha_composite(con, tray_layer)

    # light escaping the slot on the second opening
    beam = ease_out(seg(t, 4.3, 5.0))
    if beam > 0:
        bl = Image.new('RGBA', con.size, (0, 0, 0, 0))
        bd = ImageDraw.Draw(bl)
        a, b, c, e = tray_geom(o)
        bd.rectangle([P(SLOT_X0 + 10, SLOT_Y - 3), P(SLOT_X1 - 10, SLOT_Y + 4)], fill=(210, 245, 255, int(255 * beam)))
        con = add(con, bl)
        con = add(con, glow(bl, 18, 3.0 * beam))

    # disc descending from above (not clipped)
    if 1.25 <= t < 2.5:
        k = ease_in_out(seg(t, 1.25, 2.5))
        a, b, c, e = tray_geom(1.0)
        tx = (a[0] + b[0]) / 2
        ty = (a[1] + c[1]) / 2
        ycen = -160 + (ty - (-160)) * k
        tilt = 1.0 - k
        rx = 148
        ry = max(4, (92 * 0.36 - 3) * k + 120 * tilt * 0.55)
        dimg = disc_image(rx, ry, spin=t * 3.0, alpha=min(1.0, k * 4))
        con.alpha_composite(dimg, (int(tx * S - dimg.width / 2), int(ycen * S - dimg.height / 2)))
        # soft light on the disc as it falls
    # dim and sink the console for the reveal
    if dim < 0.999:
        arr = np.asarray(con).astype(np.float32)
        arr[..., :3] *= dim
        con = Image.fromarray(arr.astype(np.uint8), 'RGBA')
    shifted = Image.new('RGBA', con.size, (0, 0, 0, 0))
    shifted.alpha_composite(con, (0, int(sink * S)))
    # floor reflection
    refl_src = shifted.crop((0, int(330 * S + sink * S), W * S, int(520 * S + sink * S))).transpose(Image.FLIP_TOP_BOTTOM)
    ra = np.asarray(refl_src).astype(np.float32)
    grad = np.linspace(0.16, 0.0, ra.shape[0], dtype=np.float32)[:, None]
    ra[..., 3] *= grad
    refl = Image.fromarray(ra.astype(np.uint8), 'RGBA')
    img.alpha_composite(refl, (0, int(522 * S + sink * S)))
    img = Image.alpha_composite(img, shifted)

    # light pillar + logo reveal
    if t >= 4.6:
        k = ease_out(seg(t, 4.6, 5.4))
        pillar = Image.new('RGBA', img.size, (0, 0, 0, 0))
        pdw = ImageDraw.Draw(pillar)
        slot_y = SLOT_Y + sink
        wid = 190 * k * (1 - 0.6 * seg(t, 5.4, 6.4))
        pdw.polygon([P(640 - wid * 0.4, slot_y), P(640 + wid * 0.4, slot_y), P(640 + wid, 120), P(640 - wid, 120)],
                    fill=(90, 200, 255, int(110 * k * (1 - 0.85 * seg(t, 5.4, 6.4)))))
        img = add(img, glow(pillar, 22, 1.4))
        # flash
        flash = math.exp(-((t - 4.95) / 0.11) ** 2)
        if flash > 0.01:
            qw, qh = W // 4, H // 4
            yy, xx = np.mgrid[0:qh, 0:qw].astype(np.float32) * 4
            r = np.sqrt(((xx - 640) / 520) ** 2 + ((yy - slot_y) / 300) ** 2)
            a = np.clip(1 - r, 0, 1) ** 2 * 190 * flash
            fl = np.dstack([np.full_like(a, 210), np.full_like(a, 238), np.full_like(a, 255), a]).astype(np.uint8)
            img = add(img, Image.fromarray(fl, 'RGBA').resize(img.size, Image.BILINEAR))
        # logo: rises from the slot, scales up and comes into focus
        lk = ease_out_back(seg(t, 4.85, 5.75), 1.2)
        la = seg(t, 4.85, 5.3)
        scale = 0.55 + 0.45 * lk
        ly = slot_y + (250 - slot_y) * ease_out(seg(t, 4.85, 5.75))
        logo = LOGO.resize((max(1, int(LOGO.width * scale)), max(1, int(LOGO.height * scale))), Image.LANCZOS)
        lg = LOGO_GLOW.resize(logo.size, Image.BILINEAR)
        blur = (1 - seg(t, 4.85, 5.6)) * 10
        if blur > 0.3:
            logo = logo.filter(ImageFilter.GaussianBlur(blur * S))
        # shimmer sweep across the logo during the hold
        if 5.9 < t < 7.2:
            k2 = seg(t, 5.9, 7.2)
            sh = Image.new('L', logo.size, 0)
            sx = -logo.width * 0.3 + logo.width * 1.6 * k2
            ImageDraw.Draw(sh).polygon([(sx, 0), (sx + logo.width * 0.08, 0), (sx - logo.width * 0.05, logo.height), (sx - logo.width * 0.13, logo.height)], fill=170)
            sh = sh.filter(ImageFilter.GaussianBlur(8 * S))
            shine = Image.new('RGBA', logo.size, (255, 255, 255, 0))
            shine.putalpha(ImageChops.multiply(sh, logo.getchannel('A')))
            logo = add(logo, shine)
        if la < 1:
            arr = np.asarray(logo).astype(np.float32)
            arr[..., 3] *= la
            logo = Image.fromarray(arr.astype(np.uint8), 'RGBA')
        pos = (int(640 * S - logo.width / 2), int(ly * S - logo.height / 2))
        gl = Image.new('RGBA', img.size, (0, 0, 0, 0))
        gl.alpha_composite(lg, (max(0, pos[0]), max(0, pos[1])) if pos[0] >= 0 and pos[1] >= 0 else (0, 0))
        pulse = 0.75 + 0.25 * math.sin(t * 3.0)
        img = add(img, Image.fromarray((np.asarray(gl).astype(np.float32) * np.array([1, 1, 1, la * pulse])).astype(np.uint8), 'RGBA'))
        if pos[0] >= 0 and pos[1] >= 0:
            img.alpha_composite(logo, pos)
        # particle burst
        bk = seg(t, 4.9, 7.0)
        if 0 < bk < 1:
            bl2 = Image.new('RGBA', img.size, (0, 0, 0, 0))
            bd2 = ImageDraw.Draw(bl2)
            for (ang, dist, r, sp) in BURST:
                dd = dist * ease_out(bk) * sp
                x = 640 + math.cos(ang) * dd * 1.4
                y = 260 + math.sin(ang) * dd * 0.7
                al = int(220 * (1 - bk))
                bd2.ellipse([P(x - r, y - r), P(x + r, y + r)], fill=(150, 220, 255, al))
            img = add(img, bl2)
            img = add(img, glow(bl2, 6, 1.5))

    # global fade in/out and vignette
    out = img.convert('RGB').resize((W, H), Image.LANCZOS)
    k = fade_in * (1 - ease_in(seg(t, 7.35, 8.0)))
    if k < 0.999:
        out = Image.fromarray((np.asarray(out).astype(np.float32) * k).astype(np.uint8), 'RGB')
    return out

if __name__ != '__main__':
    pass
else:
  frames = ONLY if ONLY else range(1, FRAMES + 1)
  for n in frames:
      im = frame(n - 1)
      im.save(os.path.join(OUT, f'frame_{n:03d}.jpg'), quality=90, optimize=True)
      if n % 20 == 0:
          print('frame', n, flush=True)
  with open(os.path.join(OUT, 'manifest.txt'), 'w') as m:
      m.write(f'frames={FRAMES}\nfps={FPS}\nwidth={W}\nheight={H}\n')
