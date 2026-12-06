# PPsuperIA2 startup intro, v2: an original compact console with a round top-loading
# lid. Lid opens, a disc drops in, lid closes, the console boots, the lid reopens and
# the name rises out of the light.
import math, os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageChops

sys.argv_backup = list(sys.argv)
sys.argv = [sys.argv[0], '/tmp/_unused', '1']
import intro as base  # reuses background, logo, helpers (renders 1 throwaway frame)
sys.argv = sys.argv_backup

W, H, S, FPS = base.W, base.H, base.S, base.FPS
DURATION = 8.0
FRAMES = int(DURATION * FPS)
OUT = sys.argv[1] if len(sys.argv) > 1 else 'out2'
ONLY = [int(x) for x in sys.argv[2].split(',')] if len(sys.argv) > 2 else None
os.makedirs(OUT, exist_ok=True)
seg, clamp, ease_in_out, ease_out, ease_in, ease_out_back = base.seg, base.clamp, base.ease_in_out, base.ease_out, base.ease_in, base.ease_out_back
glow, add, disc_image = base.glow, base.add, base.disc_image

# ---------------------------------------------------------------- red palette
def make_background_red():
    yy, xx = np.mgrid[0:H * S, 0:W * S].astype(np.float32) / S
    d = np.sqrt(((xx - 640) / 900) ** 2 + ((yy - 340) / 560) ** 2)
    c0 = np.array([58, 12, 16], np.float32)
    c1 = np.array([5, 2, 3], np.float32)
    k = np.clip(d, 0, 1)[..., None] ** 1.15
    img = c0 * (1 - k) + c1 * k
    horizon = 520.0
    floor = yy > horizon
    depth = np.where(floor, (yy - horizon) / (H - horizon), 0)
    img[floor] *= (0.9 + 0.25 * depth[floor])[..., None]
    vx, vy = 640.0, 430.0
    ang = np.arctan2(yy - vy, xx - vx)
    grid = np.zeros_like(xx)
    grid[floor & (np.abs(np.sin(ang * 26)) < 0.012)] = 1
    z = 1.0 / np.maximum(depth, 1e-3)
    grid[floor & (np.abs(np.sin(z * 6.0)) < 0.06 * depth + 0.02)] = 1
    fade = np.clip(depth * 1.6, 0, 1) * np.clip(1 - np.abs(xx - 640) / 700, 0, 1)
    img += (grid * fade * 0.33)[..., None] * np.array([255, 50, 45], np.float32)
    return Image.fromarray(np.clip(img, 0, 255).astype(np.uint8), 'RGB').convert('RGBA')

def make_logo_red():
    f = base.font(118, 'Black Italic')
    parts = [('PPsuper', 'silver'), ('IA2', 'red')]
    widths = [f.getbbox(p)[2] - f.getbbox(p)[0] for p, _ in parts]
    total = sum(widths) + int(6 * S)
    hgt = f.getbbox('PPsuperIA2')[3] + int(30 * S)
    pad = int(60 * S)
    img = Image.new('RGBA', (total + 2 * pad, hgt + 2 * pad), (0, 0, 0, 0))
    x = pad
    for (text, kind), w in zip(parts, widths):
        mask = Image.new('L', img.size, 0)
        ImageDraw.Draw(mask).text((x - f.getbbox(text)[0], pad), text, font=f, fill=255)
        t = np.linspace(0, 1, img.size[1], dtype=np.float32)[:, None]
        if kind == 'silver':
            top, mid, bot = np.array([255, 255, 255]), np.array([214, 214, 220]), np.array([140, 138, 150])
        else:
            top, mid, bot = np.array([255, 150, 135]), np.array([240, 34, 40]), np.array([140, 8, 28])
        col = np.where(t < 0.55, top * (1 - t / 0.55) + mid * (t / 0.55), mid * (1 - (t - 0.55) / 0.45) + bot * ((t - 0.55) / 0.45))
        col = np.repeat(col[:, None, :], img.size[0], axis=1)
        img = Image.alpha_composite(img, Image.fromarray(np.dstack([col, np.asarray(mask, np.float32)]).astype(np.uint8), 'RGBA'))
        x += w + int(6 * S)
    ft = base.font(20, 'SemiBold')
    tag = 'E M U L A D O R   D E   P S 2'
    tw = ft.getbbox(tag)[2]
    ImageDraw.Draw(img).text(((img.size[0] - tw) // 2, pad + int(138 * S)), tag, font=ft, fill=(240, 205, 205, 230))
    return img

BACKGROUND = make_background_red()
LOGO = make_logo_red()
LOGO_GLOW = glow(base.tinted(LOGO, (255, 40, 40)), 14, 1.6)
RED = (255, 45, 45)
WARM = (255, 120, 100)

# ---------------------------------------------------------------- camera
CAM = np.array([0.0, 450.0, 930.0])
TGT = np.array([0.0, -40.0, 0.0])
FOCAL = 900.0
_f = TGT - CAM; _f /= np.linalg.norm(_f)
_r = np.cross(_f, [0, 1, 0]); _r /= np.linalg.norm(_r)
_u = np.cross(_r, _f)
CY0 = 395.0

def proj(p, sink=0.0):
    d = np.asarray(p, float) - CAM
    x, y, z = d @ _r, d @ _u, d @ _f
    return (640 + FOCAL * x / z) * S, (CY0 - FOCAL * y / z + sink) * S

def projs(pts, sink=0.0):
    d = np.asarray(pts, float) - CAM
    x, y, z = d @ _r, d @ _u, d @ _f
    return [((640 + FOCAL * a / c) * S, (CY0 - FOCAL * b / c + sink) * S) for a, b, c in zip(x, y, z)]

VIEW = (CAM - TGT) / np.linalg.norm(CAM - TGT)

# ---------------------------------------------------------------- geometry (world units)
HX, HZ, RAD, THICK = 290.0, 195.0, 80.0, 62.0     # body half sizes, corner radius, height
LID_C = np.array([70.0, 0.0, -5.0])               # lid centre on the top face
LID_R = 150.0
RING_R = 160.0
WELL_D = 24.0
HINGE_Z = LID_C[2] - LID_R

def rounded_rect(hx, hz, rad, y, n=18):
    pts = []
    for (cx, cz, a0) in [(hx - rad, hz - rad, 0), (-hx + rad, hz - rad, 90), (-hx + rad, -hz + rad, 180), (hx - rad, -hz + rad, 270)]:
        for i in range(n + 1):
            a = math.radians(a0 + 90 * i / n)
            pts.append((cx + rad * math.cos(a), y, cz + rad * math.sin(a)))
    return pts

def circle(c, r, y, n=96):
    return [(c[0] + r * math.cos(2 * math.pi * i / n), y, c[2] + r * math.sin(2 * math.pi * i / n)) for i in range(n)]

def hull(points):
    pts = sorted(set((round(x, 1), round(y, 1)) for x, y in points))
    if len(pts) < 3:
        return pts
    def cross(o, a, b):
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])
    lower, upper = [], []
    for p in pts:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0:
            lower.pop()
        lower.append(p)
    for p in reversed(pts):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0:
            upper.pop()
        upper.append(p)
    return lower[:-1] + upper[:-1]

def grad_fill(img, poly, top_rgb, bottom_rgb, y0, y1, alpha=255):
    """Fill a polygon with a vertical gradient between screen y0..y1 (already scaled)."""
    mask = Image.new('L', img.size, 0)
    ImageDraw.Draw(mask).polygon(poly, fill=alpha)
    hh = img.size[1]
    t = np.clip((np.arange(hh, dtype=np.float32) - y0) / max(1.0, (y1 - y0)), 0, 1)[:, None]
    col = np.array(top_rgb, np.float32) * (1 - t) + np.array(bottom_rgb, np.float32) * t
    layer = np.repeat(col[:, None, :], img.size[0], axis=1)
    lay = Image.fromarray(np.dstack([layer, np.full(layer.shape[:2], 255, np.float32)]).astype(np.uint8), 'RGBA')
    img.paste(lay, (0, 0), mask)

def tinted_red(layer):
    return base.tinted(layer, (255, 60, 50))

def lid_point(p, ang):
    """Rotate a point of the closed lid about the hinge (x axis at z=HINGE_Z, y=0)."""
    x, y, z = p
    rz, ry = z - HINGE_Z, y
    ca, sa = math.cos(ang), math.sin(ang)
    return (x, ry * ca + rz * sa, HINGE_Z + rz * ca - ry * sa)

# ---------------------------------------------------------------- timeline
def lid_angle(t):
    if t < 0.7:
        return 0.0
    if t < 1.5:
        return math.radians(104) * ease_out_back(seg(t, 0.7, 1.5), 1.1)
    if t < 2.6:
        return math.radians(104)
    if t < 3.3:
        return math.radians(104) * (1 - ease_in(seg(t, 2.6, 3.3)) ** 0.9)
    if t < 4.25:
        return 0.0
    if t < 4.95:
        return math.radians(78) * ease_out(seg(t, 4.25, 4.95))
    return math.radians(78)

def draw_body(img, sink, boot):
    d = ImageDraw.Draw(img)
    top = rounded_rect(HX, HZ, RAD, 0.0)
    bot = rounded_rect(HX, HZ, RAD, -THICK)
    ptop = projs(top, sink)
    pbot = projs(bot, sink)
    # side walls: hull of top and bottom outlines, dark gradient
    side = hull(ptop + pbot)
    ys = [p[1] for p in side]
    grad_fill(img, side, (34, 38, 48), (10, 11, 15), min(ys) + (max(ys) - min(ys)) * 0.55, max(ys))
    # a seam line around the side, and the front light strip
    seam = projs(rounded_rect(HX, HZ, RAD, -THICK * 0.62), sink)
    front_seam = [p for p, w in zip(seam, rounded_rect(HX, HZ, RAD, 0)) if w[2] > -HZ * 0.2]
    d.line(front_seam, fill=(8, 9, 12, 255), width=S * 2)
    strip_world = [p for p in rounded_rect(HX - 1, HZ - 1, RAD, -THICK * 0.36) if p[2] > HZ * 0.55]
    strip_world.sort(key=lambda p: p[0])
    strip = projs(strip_world, sink)
    # top face with gradient (back lighter -> front darker sheen)
    ys = [p[1] for p in ptop]
    grad_fill(img, ptop, (58, 64, 80), (30, 33, 42), min(ys), max(ys))
    # bevel highlight on the front edge of the top face
    front_edge = [p for p, w in zip(ptop, top) if w[2] > HZ * 0.2]
    front_edge.sort(key=lambda p: p[0])
    d.line(front_edge, fill=(128, 140, 166, 255), width=S * 2)
    return strip

def draw_top_details(img, sink, boot, t):
    d = ImageDraw.Draw(img)
    # vents on the left part of the top
    for i in range(7):
        z = -95 + i * 24
        a, b = projs([(-235, 0.5, z), (-120, 0.5, z)], sink)
        d.line([a, b], fill=(14, 16, 21, 255), width=int(S * 3.2))
        a2, b2 = projs([(-235, 0.5, z + 4), (-120, 0.5, z + 4)], sink)
        d.line([a2, b2], fill=(72, 80, 98, 255), width=S)
    # power button (front-left)
    pc = (-178, 0.5, 132)
    outer = projs(circle(pc, 20, 0.5, 48), sink)
    d.polygon(outer, fill=(22, 24, 31, 255), outline=(92, 102, 122, 255))
    inner = projs(circle(pc, 12, 2.0, 48), sink)
    d.polygon(inner, fill=(38, 42, 54, 255))
    standby = 0.35 + 0.15 * math.sin(t * 4)
    col = (255, int(150 * (1 - boot) + 45 * boot), int(40 * (1 - boot) + 45 * boot))
    led = Image.new('RGBA', img.size, (0, 0, 0, 0))
    ImageDraw.Draw(led).line(projs(circle(pc, 16, 1.0, 48), sink) + [projs(circle(pc, 16, 1.0, 48), sink)[0]],
                             fill=col + (int(255 * max(standby * (1 - boot), boot)),), width=int(S * 2.5))
    return led

def frame(n, out_size=None):
    t = n / FPS
    img = BACKGROUND.copy()
    fade_in = ease_out(seg(t, 0.0, 0.8))
    reveal = ease_in_out(seg(t, 4.8, 5.9))
    sink = 75 * reveal
    dim = 1.0 - 0.62 * reveal
    boot = ease_out(seg(t, 3.3, 4.15))
    ang = lid_angle(t)

    # ambient particles
    pl = Image.new('RGBA', img.size, (0, 0, 0, 0))
    pd = ImageDraw.Draw(pl)
    for (x, y, r, sp, ph) in base.PARTICLES:
        yy = (y - sp * t * 3) % H
        tw = 0.5 + 0.5 * math.sin(ph + t * 2.2)
        pd.ellipse([base.P(x - r, yy - r), base.P(x + r, yy + r)], fill=(255, 120, 100, int(85 * tw * fade_in)))
    img = add(img, pl)

    con = Image.new('RGBA', img.size, (0, 0, 0, 0))
    # shadow
    sh = Image.new('RGBA', img.size, (0, 0, 0, 0))
    ImageDraw.Draw(sh).polygon(projs(rounded_rect(HX + 30, HZ + 20, RAD, -THICK), 0), fill=(0, 0, 0, 190))
    con = Image.alpha_composite(con, sh.filter(ImageFilter.GaussianBlur(16 * S)))
    strip = draw_body(con, 0, boot)
    led = draw_top_details(con, 0, boot, t)
    lights = Image.new('RGBA', img.size, (0, 0, 0, 0))
    ld = ImageDraw.Draw(lights)
    # front light strip fills from the centre outwards while booting
    if boot > 0 and len(strip) > 2:
        mid = len(strip) // 2
        k = max(1, int(mid * boot))
        ld.line(strip[mid - k:mid + k], fill=RED + (255,), width=int(S * 2.5))
    # accent ring around the lid: dim, then traced round while booting
    ring = projs(circle(LID_C, RING_R, 0.6, 128), 0)
    con_d = ImageDraw.Draw(con)
    con_d.line(ring + [ring[0]], fill=(18, 20, 27, 255), width=int(S * 4))
    con_d.line(ring + [ring[0]], fill=(66, 74, 92, 255), width=S)
    if boot > 0:
        k = int(len(ring) * boot)
        start = len(ring) // 4  # start at the front
        arc = [ring[(start + i) % len(ring)] for i in range(k + 1)]
        if len(arc) > 1:
            ld.line(arc, fill=RED + (255,), width=int(S * 3))
    lights = Image.alpha_composite(lights, led)

    # well (visible while the lid is open)
    well_light = ease_out(seg(t, 4.3, 5.0))
    if ang > 0.01:
        rim = projs(circle(LID_C, LID_R, 0.0, 96), 0)
        floor = projs(circle(LID_C, LID_R - 4, -WELL_D, 96), 0)
        wd = ImageDraw.Draw(con)
        wall = hull(rim + floor)
        wd.polygon(wall, fill=(9, 10, 14, 255))
        wd.polygon(floor, fill=(20, 22, 29, 255))
        # spindle, laser sled
        sp = projs(circle(LID_C, 22, -WELL_D + 10, 48), 0)
        wd.polygon(sp, fill=(70, 76, 90, 255), outline=(120, 128, 146, 255))
        sled = projs([(LID_C[0] + 34, -WELL_D + 2, LID_C[2] - 18), (LID_C[0] + 120, -WELL_D + 2, LID_C[2] - 18),
                      (LID_C[0] + 120, -WELL_D + 2, LID_C[2] + 18), (LID_C[0] + 34, -WELL_D + 2, LID_C[2] + 18)], 0)
        wd.polygon(sled, fill=(34, 38, 48, 255), outline=(80, 88, 106, 255))
        lens = projs(circle((LID_C[0] + 72, 0, LID_C[2]), 7, -WELL_D + 4, 24), 0)
        wd.polygon(lens, fill=(255, 40, 50, 255))
        # disc resting in the well
        if 2.5 <= t < 4.25:
            dc = projs(circle(LID_C, 120, -WELL_D + 12, 64), 0)
            xs, ys = [p[0] for p in dc], [p[1] for p in dc]
            dimg = disc_image((max(xs) - min(xs)) / 2 / S, (max(ys) - min(ys)) / 2 / S, spin=t * (0.6 + 6 * boot))
            con.alpha_composite(dimg, (int((max(xs) + min(xs)) / 2 - dimg.width / 2), int((max(ys) + min(ys)) / 2 - dimg.height / 2)))
        if well_light > 0:
            wl = Image.new('RGBA', img.size, (0, 0, 0, 0))
            ImageDraw.Draw(wl).polygon(floor, fill=(255, 205, 195, int(170 * well_light)))
            con = add(con, wl)
            lights = Image.alpha_composite(lights, glow(tinted_red(wl), 20, 1.8 * well_light))

    # hinge block at the back of the lid
    hb = projs([(LID_C[0] - 55, 0, HINGE_Z - 4), (LID_C[0] + 55, 0, HINGE_Z - 4), (LID_C[0] + 55, 9, HINGE_Z - 4), (LID_C[0] - 55, 9, HINGE_Z - 4)], 0)
    ImageDraw.Draw(con).polygon(hb, fill=(26, 28, 36, 255), outline=(70, 76, 92, 255))
    # lid: thickness edge + visible face (top while nearly closed, underside once open)
    lid_top = [lid_point(p, ang) for p in circle(LID_C, LID_R, 4.0, 96)]
    lid_bot = [lid_point(p, ang) for p in circle(LID_C, LID_R, 0.0, 96)]
    plt, plb = projs(lid_top, 0), projs(lid_bot, 0)
    ldw = ImageDraw.Draw(con)
    ldw.polygon(hull(plt + plb), fill=(20, 22, 29, 255))
    normal = np.array([0.0, math.cos(ang), -math.sin(ang)])
    if normal @ VIEW > 0:
        ys = [p[1] for p in plt]
        grad_fill(con, plt, (66, 72, 90), (36, 40, 52), min(ys), max(ys))
        # concentric gloss rings on the lid
        for rr, colr in ((LID_R - 22, (78, 86, 106, 255)), (LID_R - 60, (72, 80, 98, 255))):
            ring2 = projs([lid_point(p, ang) for p in circle(LID_C, rr, 4.2, 96)], 0)
            ldw.line(ring2 + [ring2[0]], fill=colr, width=S)
        # small emblem dot in the centre
        em = projs([lid_point(p, ang) for p in circle(LID_C, 10, 4.3, 32)], 0)
        ldw.polygon(em, fill=(255, 50, 50, int(120 + 135 * boot)))
    else:
        ldw.polygon(plb, fill=(16, 18, 24, 255))
        for rr in (LID_R - 15, LID_R - 50, LID_R - 90):
            ring2 = projs([lid_point(p, ang) for p in circle(LID_C, rr, -0.2, 96)], 0)
            ldw.line(ring2 + [ring2[0]], fill=(34, 38, 48, 255), width=S)
        for k in range(12):
            a = 2 * math.pi * k / 12
            p0 = lid_point((LID_C[0] + 25 * math.cos(a), -0.2, LID_C[2] + 25 * math.sin(a)), ang)
            p1 = lid_point((LID_C[0] + (LID_R - 15) * math.cos(a), -0.2, LID_C[2] + (LID_R - 15) * math.sin(a)), ang)
            ldw.line(projs([p0, p1], 0), fill=(30, 34, 44, 255), width=S)
        if well_light > 0:
            # the inside of the lid catches the light from the well
            lw = Image.new('RGBA', img.size, (0, 0, 0, 0))
            ImageDraw.Draw(lw).polygon(plb, fill=(255, 80, 70, int(45 * well_light)))
            con = add(con, lw)

    # disc dropping in (in front of the open lid)
    if 1.25 <= t < 2.5:
        k = ease_in_out(seg(t, 1.25, 2.5))
        y = 430 * (1 - k) + (-WELL_D + 12) * k
        tilt = (1 - k) * 0.5
        c2 = (LID_C[0], y, LID_C[2] + 30 * (1 - k))
        pts = [(c2[0] + 120 * math.cos(a), c2[1] + 120 * math.sin(a) * math.sin(tilt), c2[2] + 120 * math.sin(a) * math.cos(tilt))
               for a in np.linspace(0, 2 * math.pi, 64, endpoint=False)]
        dc = projs(pts, 0)
        xs, ys = [p[0] for p in dc], [p[1] for p in dc]
        dimg = disc_image((max(xs) - min(xs)) / 2 / S, max(2, (max(ys) - min(ys)) / 2 / S), spin=t * 2.5, alpha=min(1.0, k * 5))
        con.alpha_composite(dimg, (int((max(xs) + min(xs)) / 2 - dimg.width / 2), int((max(ys) + min(ys)) / 2 - dimg.height / 2)))

    con = Image.alpha_composite(con, lights)
    con = add(con, glow(lights, 10, 2.0))
    # specular sweep across the top at boot
    if 3.45 < t < 4.45:
        kk = seg(t, 3.45, 4.45)
        top_poly = projs(rounded_rect(HX, HZ, RAD, 0.0), 0)
        m = Image.new('L', img.size, 0)
        ImageDraw.Draw(m).polygon(top_poly, fill=255)
        sw = Image.new('RGBA', img.size, (0, 0, 0, 0))
        sx = (180 + 1000 * kk) * S
        ImageDraw.Draw(sw).polygon([(sx, 250 * S), (sx + 90 * S, 250 * S), (sx - 10 * S, 600 * S), (sx - 100 * S, 600 * S)], fill=(255, 255, 255, 60))
        sw.putalpha(ImageChops.multiply(sw.getchannel('A'), m))
        con = add(con, sw.filter(ImageFilter.GaussianBlur(8 * S)))

    if dim < 0.999:
        arr = np.asarray(con).astype(np.float32)
        arr[..., :3] *= dim
        con = Image.fromarray(arr.astype(np.uint8), 'RGBA')
    shifted = Image.new('RGBA', con.size, (0, 0, 0, 0))
    shifted.alpha_composite(con, (0, int(sink * S)))
    # floor reflection of the body
    y_floor = proj((0, -THICK, HZ), sink)[1] / S
    top_y = int((proj((0, 0, -HZ), sink)[1] / S - 10) * S)
    crop = shifted.crop((0, max(0, int(y_floor * S) - 160 * S), W * S, int(y_floor * S))).transpose(Image.FLIP_TOP_BOTTOM)
    ra = np.asarray(crop).astype(np.float32)
    ra[..., 3] *= np.linspace(0.14, 0.0, ra.shape[0], dtype=np.float32)[:, None]
    img.alpha_composite(Image.fromarray(ra.astype(np.uint8), 'RGBA'), (0, int(y_floor * S)))
    img = Image.alpha_composite(img, shifted)

    # beam + logo
    if t >= 4.6:
        well_c = proj((LID_C[0], -WELL_D, LID_C[2]), sink)
        wx, wy = well_c[0] / S, well_c[1] / S
        k = ease_out(seg(t, 4.6, 5.4))
        pillar = Image.new('RGBA', img.size, (0, 0, 0, 0))
        wid = 170 * k * (1 - 0.6 * seg(t, 5.4, 6.4))
        ImageDraw.Draw(pillar).polygon([base.P(wx - wid * 0.55, wy), base.P(wx + wid * 0.55, wy), base.P(640 + wid * 1.1, 110), base.P(640 - wid * 1.1, 110)],
                                       fill=(255, 70, 60, int(110 * k * (1 - 0.85 * seg(t, 5.4, 6.4)))))
        img = add(img, glow(pillar, 22, 1.4))
        flash = math.exp(-((t - 4.95) / 0.11) ** 2)
        if flash > 0.01:
            qw, qh = W // 4, H // 4
            yy, xx = np.mgrid[0:qh, 0:qw].astype(np.float32) * 4
            rr = np.sqrt(((xx - wx) / 520) ** 2 + ((yy - wy) / 300) ** 2)
            a = np.clip(1 - rr, 0, 1) ** 2 * 190 * flash
            fl = np.dstack([np.full_like(a, 255), np.full_like(a, 214), np.full_like(a, 205), a]).astype(np.uint8)
            img = add(img, Image.fromarray(fl, 'RGBA').resize(img.size, Image.BILINEAR))
        lk = ease_out_back(seg(t, 4.85, 5.75), 1.2)
        la = seg(t, 4.85, 5.3)
        scale = 0.55 + 0.45 * lk
        ly = wy + (215 - wy) * ease_out(seg(t, 4.85, 5.75))
        lx = wx + (640 - wx) * ease_out(seg(t, 4.85, 5.75))
        logo = LOGO.resize((max(1, int(LOGO.width * scale)), max(1, int(LOGO.height * scale))), Image.LANCZOS)
        lg = LOGO_GLOW.resize(logo.size, Image.BILINEAR)
        blur = (1 - seg(t, 4.85, 5.6)) * 10
        if blur > 0.3:
            logo = logo.filter(ImageFilter.GaussianBlur(blur * S))
        if 5.9 < t < 7.2:
            k2 = seg(t, 5.9, 7.2)
            shm = Image.new('L', logo.size, 0)
            sx = -logo.width * 0.3 + logo.width * 1.6 * k2
            ImageDraw.Draw(shm).polygon([(sx, 0), (sx + logo.width * 0.08, 0), (sx - logo.width * 0.05, logo.height), (sx - logo.width * 0.13, logo.height)], fill=170)
            shm = shm.filter(ImageFilter.GaussianBlur(8 * S))
            shine = Image.new('RGBA', logo.size, (255, 255, 255, 0))
            shine.putalpha(ImageChops.multiply(shm, logo.getchannel('A')))
            logo = add(logo, shine)
        if la < 1:
            arr = np.asarray(logo).astype(np.float32)
            arr[..., 3] *= la
            logo = Image.fromarray(arr.astype(np.uint8), 'RGBA')
        pos = (int(lx * S - logo.width / 2), int(ly * S - logo.height / 2))
        pulse = 0.75 + 0.25 * math.sin(t * 3.0)
        gl = Image.new('RGBA', img.size, (0, 0, 0, 0))
        gl.paste(lg, pos, lg)
        img = add(img, Image.fromarray((np.asarray(gl).astype(np.float32) * np.array([1, 1, 1, la * pulse])).astype(np.uint8), 'RGBA'))
        tmp = Image.new('RGBA', img.size, (0, 0, 0, 0))
        tmp.paste(logo, pos, logo)
        img = Image.alpha_composite(img, tmp)
        bk = seg(t, 4.9, 7.0)
        if 0 < bk < 1:
            bl2 = Image.new('RGBA', img.size, (0, 0, 0, 0))
            bd2 = ImageDraw.Draw(bl2)
            for (a0, dist, r, sp) in base.BURST:
                dd = dist * ease_out(bk) * sp
                x = 640 + math.cos(a0) * dd * 1.4
                y = 230 + math.sin(a0) * dd * 0.7
                bd2.ellipse([base.P(x - r, y - r), base.P(x + r, y + r)], fill=(255, 150, 120, int(220 * (1 - bk))))
            img = add(img, bl2)
            img = add(img, glow(bl2, 6, 1.5))

    out = img.convert('RGB').resize(out_size or (W, H), Image.LANCZOS)
    kf = fade_in * (1 - ease_in(seg(t, 7.35, 8.0)))
    if kf < 0.999:
        out = Image.fromarray((np.asarray(out).astype(np.float32) * kf).astype(np.uint8), 'RGB')
    return out

if __name__ == '__main__':
    frames = ONLY if ONLY else range(1, FRAMES + 1)
    for n in frames:
        frame(n - 1).save(os.path.join(OUT, f'frame_{n:03d}.jpg'), quality=90, optimize=True)
        if n % 20 == 0:
            print('frame', n, flush=True)
    with open(os.path.join(OUT, 'manifest.txt'), 'w') as m:
        m.write(f'frames={FRAMES}\nfps={FPS}\nwidth={W}\nheight={H}\n')
